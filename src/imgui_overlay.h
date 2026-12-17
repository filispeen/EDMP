#pragma once

#include "edmp_engine.h"
#include "media_provider.h"
#include "provider_registry.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace edmp {

struct OverlayRenderContext {
    bool* overlay_open = nullptr;
    void* artwork_texture_id = nullptr;
    std::uint32_t artwork_width = 0u;
    std::uint32_t artwork_height = 0u;
};

// Returns the active synced lyric line index for position_ms, or -1 if unsynced/empty/before first line.
[[nodiscard]] int FindActiveLyricIndex(const LyricsSnapshot& lyrics,
                                       std::uint64_t position_ms) noexcept;

// Formats milliseconds as "M:SS" or "H:MM:SS" into buf (always NUL-terminated when buf_size > 0).
void FormatDurationMs(std::uint64_t ms, char* buf, std::size_t buf_size) noexcept;

// State machine for the Seek slider: prevents 250ms position ticks from fighting user drag,
// and commits EDMP_CMD_SEEK_MS only on release / click.
struct SeekSliderState {
    bool is_dragging = false;
    float drag_pos_sec = 0.0f;

    [[nodiscard]] float DisplayValueSec(std::uint64_t incoming_pos_ms,
                                        std::uint64_t duration_ms) const noexcept;

    [[nodiscard]] std::optional<std::uint64_t> UpdateInteraction(
        float slider_value_sec, bool slider_changed, bool is_item_active,
        bool is_item_deactivated_after_edit, std::uint64_t duration_ms) noexcept;

    void Reset() noexcept {
        is_dragging = false;
        drag_pos_sec = 0.0f;
    }
};

void RenderEdmpOverlay(EdmpEngine& engine, ProviderRegistry& registry,
                       OverlayRenderContext* ctx = nullptr);

}  // namespace edmp
