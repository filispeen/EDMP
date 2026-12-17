#pragma once

#include "config.h"
#include "edmp_engine.h"
#include "media_provider.h"
#include "provider_registry.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace edmp {

enum class OverlayKeyAction : std::uint8_t {
    PassThrough = 0,
    ConsumeToggleOpened = 1,
    ConsumeToggleClosed = 2,
    ConsumeOverlayInput = 3,
};

// Pure, platform-independent state machine for overlay open/close & input interception.
class OverlayInputState {
public:
    void SetHotkey(std::uint32_t vk) noexcept {
        hotkey_.store(SanitizeOverlayHotkey(vk), std::memory_order_release);
    }

    [[nodiscard]] std::uint32_t Hotkey() const noexcept {
        return hotkey_.load(std::memory_order_acquire);
    }

    void SetOpen(bool open) noexcept { open_.store(open, std::memory_order_release); }

    [[nodiscard]] bool IsOpen() const noexcept { return open_.load(std::memory_order_acquire); }

    [[nodiscard]] bool ShouldInterceptInput() const noexcept { return IsOpen(); }

    // Processes a WM_KEYDOWN / WM_SYSKEYDOWN event.
    // is_repeat corresponds to ((lParam & (1 << 30)) != 0) on Win32.
    [[nodiscard]] OverlayKeyAction OnKeyDown(std::uint32_t vk, bool is_repeat) noexcept {
        const std::uint32_t toggle_vk = hotkey_.load(std::memory_order_acquire);
        const bool currently_open = open_.load(std::memory_order_acquire);

        if (vk == toggle_vk) {
            if (is_repeat) {
                return currently_open ? OverlayKeyAction::ConsumeOverlayInput
                                      : OverlayKeyAction::PassThrough;
            }
            const bool next_open = !currently_open;
            open_.store(next_open, std::memory_order_release);
            return next_open ? OverlayKeyAction::ConsumeToggleOpened
                             : OverlayKeyAction::ConsumeToggleClosed;
        }

        // ESC closes the overlay only when currently open.
        if (vk == 0x1Bu && currently_open) {
            if (is_repeat) {
                return OverlayKeyAction::ConsumeOverlayInput;
            }
            open_.store(false, std::memory_order_release);
            return OverlayKeyAction::ConsumeToggleClosed;
        }

        return currently_open ? OverlayKeyAction::ConsumeOverlayInput
                              : OverlayKeyAction::PassThrough;
    }

private:
    std::atomic<bool> open_{false};
    std::atomic<std::uint32_t> hotkey_{kDefaultOverlayHotkey};
};

struct DecodedArtwork {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::vector<std::uint8_t> rgba;
};

// Decodes an ArtworkSnapshot (RGBA8 on all platforms; PNG/JPEG via WIC on Windows) into RGBA8.
// Never throws; returns false cleanly on empty, oversized (>2048x2048), or corrupt data.
[[nodiscard]] bool DecodeArtworkToRgba8(const ArtworkSnapshot& snap, DecodedArtwork& out);

// Tracks generation-gated artwork decoding lifecycle independently of GPU SRV creation.
class ArtworkCacheState {
public:
    enum class UpdateOutcome : std::uint8_t {
        Unchanged = 0,
        DecodedNew = 1,
        ClearedOrFallback = 2,
    };

    [[nodiscard]] UpdateOutcome SyncSnapshot(const ArtworkSnapshot& snap,
                                             DecodedArtwork& out_decoded);

    void Reset() noexcept {
        last_generation_ = 0u;
        has_valid_artwork_ = false;
        width_ = 0u;
        height_ = 0u;
    }

    [[nodiscard]] bool HasValidArtwork() const noexcept { return has_valid_artwork_; }
    [[nodiscard]] std::uint64_t LastGeneration() const noexcept { return last_generation_; }
    [[nodiscard]] std::uint32_t Width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height_; }
    [[nodiscard]] std::uint64_t DecodeCount() const noexcept { return decode_count_; }

private:
    std::uint64_t last_generation_ = 0u;
    bool has_valid_artwork_ = false;
    std::uint32_t width_ = 0u;
    std::uint32_t height_ = 0u;
    std::uint64_t decode_count_ = 0u;
};

// Standalone Direct3D 11 / DXGI + Win32 Dear ImGui overlay host.
// Safe no-op stub on non-Windows platforms.
class D3D11OverlayHost {
public:
    static bool Install(EdmpEngine& engine, ProviderRegistry& registry);
    static void Shutdown(bool process_terminating) noexcept;
    [[nodiscard]] static bool IsInstalled() noexcept;
    [[nodiscard]] static bool IsOverlayOpen() noexcept;
    static void SetOverlayOpen(bool open) noexcept;
};

}  // namespace edmp
