#include "d3d11_overlay_host.h"
#include "test_check.h"

#include <cstdint>
#include <iostream>
#include <vector>

namespace {

void TestOverlayInputStateMachine() {
    edmp::OverlayInputState st;
    EDMP_CHECK(!st.IsOpen());
    EDMP_CHECK(!st.ShouldInterceptInput());
    EDMP_CHECK(st.Hotkey() == edmp::kDefaultOverlayHotkey);  // VK_F6 (0x75)

    // Closed state: normal keys and ESC pass through untouched to the game.
    EDMP_CHECK(st.OnKeyDown('W', false) == edmp::OverlayKeyAction::PassThrough);
    EDMP_CHECK(st.OnKeyDown(0x1Bu, false) == edmp::OverlayKeyAction::PassThrough);
    EDMP_CHECK(!st.IsOpen());

    // Auto-repeat of hotkey while closed must NOT open overlay.
    EDMP_CHECK(st.OnKeyDown(0x75u, true) == edmp::OverlayKeyAction::PassThrough);
    EDMP_CHECK(!st.IsOpen());

    // Fresh press of F6 opens overlay.
    EDMP_CHECK(st.OnKeyDown(0x75u, false) == edmp::OverlayKeyAction::ConsumeToggleOpened);
    EDMP_CHECK(st.IsOpen());
    EDMP_CHECK(st.ShouldInterceptInput());

    // Auto-repeat of F6 while open must NOT close overlay (consumed by overlay).
    EDMP_CHECK(st.OnKeyDown(0x75u, true) == edmp::OverlayKeyAction::ConsumeOverlayInput);
    EDMP_CHECK(st.IsOpen());

    // Normal keys while open are intercepted by overlay.
    EDMP_CHECK(st.OnKeyDown('A', false) == edmp::OverlayKeyAction::ConsumeOverlayInput);
    EDMP_CHECK(st.IsOpen());

    // Auto-repeat of ESC while open does not close; fresh ESC closes overlay.
    EDMP_CHECK(st.OnKeyDown(0x1Bu, true) == edmp::OverlayKeyAction::ConsumeOverlayInput);
    EDMP_CHECK(st.IsOpen());
    EDMP_CHECK(st.OnKeyDown(0x1Bu, false) == edmp::OverlayKeyAction::ConsumeToggleClosed);
    EDMP_CHECK(!st.IsOpen());
    EDMP_CHECK(!st.ShouldInterceptInput());

    // Toggle open and closed again with F6.
    EDMP_CHECK(st.OnKeyDown(0x75u, false) == edmp::OverlayKeyAction::ConsumeToggleOpened);
    EDMP_CHECK(st.IsOpen());
    EDMP_CHECK(st.OnKeyDown(0x75u, false) == edmp::OverlayKeyAction::ConsumeToggleClosed);
    EDMP_CHECK(!st.IsOpen());

    // Custom hotkey F7 (0x76): old F6 passes through, F7 toggles.
    st.SetHotkey(0x76u);
    EDMP_CHECK(st.Hotkey() == 0x76u);
    EDMP_CHECK(st.OnKeyDown(0x75u, false) == edmp::OverlayKeyAction::PassThrough);
    EDMP_CHECK(st.OnKeyDown(0x76u, false) == edmp::OverlayKeyAction::ConsumeToggleOpened);
    EDMP_CHECK(st.IsOpen());
    st.SetOpen(false);
    EDMP_CHECK(!st.IsOpen());

    // Invalid hotkey (ESC / 0) sanitizes back to default F6.
    st.SetHotkey(0x1Bu);
    EDMP_CHECK(st.Hotkey() == edmp::kDefaultOverlayHotkey);
    st.SetHotkey(0u);
    EDMP_CHECK(st.Hotkey() == edmp::kDefaultOverlayHotkey);
}

void TestArtworkCacheLifecycleAndFallback() {
    edmp::ArtworkCacheState cache;
    edmp::DecodedArtwork decoded{};

    EDMP_CHECK(!cache.HasValidArtwork());
    EDMP_CHECK(cache.DecodeCount() == 0u);

    // Generation 1: valid 2x2 RGBA8 artwork
    edmp::ArtworkSnapshot valid_rgba{};
    valid_rgba.format = edmp::ArtworkFormat::Rgba8;
    valid_rgba.width = 2u;
    valid_rgba.height = 2u;
    valid_rgba.bytes.assign(16u, 0xCCu);
    valid_rgba.generation = 1u;

    EDMP_CHECK(cache.SyncSnapshot(valid_rgba, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::DecodedNew);
    EDMP_CHECK(cache.HasValidArtwork());
    EDMP_CHECK(cache.Width() == 2u);
    EDMP_CHECK(cache.Height() == 2u);
    EDMP_CHECK(cache.DecodeCount() == 1u);
    EDMP_CHECK(decoded.rgba.size() == 16u);

    // Same generation -> no redundant decode
    EDMP_CHECK(cache.SyncSnapshot(valid_rgba, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::Unchanged);
    EDMP_CHECK(cache.DecodeCount() == 1u);

    // Generation 2: empty buffer -> clears artwork cleanly (fallback icon)
    edmp::ArtworkSnapshot empty_snap{};
    empty_snap.format = edmp::ArtworkFormat::None;
    empty_snap.generation = 2u;
    EDMP_CHECK(cache.SyncSnapshot(empty_snap, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::ClearedOrFallback);
    EDMP_CHECK(!cache.HasValidArtwork());
    EDMP_CHECK(cache.Width() == 0u);
    EDMP_CHECK(cache.Height() == 0u);

    // Generation 3: truncated/mismatched RGBA8 buffer -> fail safely to fallback
    edmp::ArtworkSnapshot truncated_rgba{};
    truncated_rgba.format = edmp::ArtworkFormat::Rgba8;
    truncated_rgba.width = 4u;
    truncated_rgba.height = 4u;
    truncated_rgba.bytes = {1u, 2u, 3u, 4u};  // Needs 64 bytes
    truncated_rgba.generation = 3u;
    EDMP_CHECK(cache.SyncSnapshot(truncated_rgba, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::ClearedOrFallback);
    EDMP_CHECK(!cache.HasValidArtwork());

    // Generation 4: corrupt JPEG bytes -> never crashes, falls back cleanly
    edmp::ArtworkSnapshot corrupt_jpeg{};
    corrupt_jpeg.format = edmp::ArtworkFormat::Jpeg;
    corrupt_jpeg.bytes = {0xFFu, 0xD8u, 0x00u, 0x11u, 0x22u, 0x33u};
    corrupt_jpeg.generation = 4u;
    EDMP_CHECK(cache.SyncSnapshot(corrupt_jpeg, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::ClearedOrFallback);
    EDMP_CHECK(!cache.HasValidArtwork());

    // Generation 5: oversized dimensions rejected safely
    edmp::ArtworkSnapshot oversized{};
    oversized.format = edmp::ArtworkFormat::Rgba8;
    oversized.width = 4096u;
    oversized.height = 4096u;
    oversized.bytes = {0xFFu};
    oversized.generation = 5u;
    EDMP_CHECK(cache.SyncSnapshot(oversized, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::ClearedOrFallback);
    EDMP_CHECK(!cache.HasValidArtwork());

    // Generation 6: recovery with a valid 4x4 RGBA8 artwork
    edmp::ArtworkSnapshot valid_4x4{};
    valid_4x4.format = edmp::ArtworkFormat::Rgba8;
    valid_4x4.width = 4u;
    valid_4x4.height = 4u;
    valid_4x4.bytes.assign(64u, 0x7Fu);
    valid_4x4.generation = 6u;
    EDMP_CHECK(cache.SyncSnapshot(valid_4x4, decoded) ==
               edmp::ArtworkCacheState::UpdateOutcome::DecodedNew);
    EDMP_CHECK(cache.HasValidArtwork());
    EDMP_CHECK(cache.Width() == 4u);
    EDMP_CHECK(cache.Height() == 4u);
    EDMP_CHECK(decoded.rgba.size() == 64u);
}

}  // namespace

int main() {
    TestOverlayInputStateMachine();
    TestArtworkCacheLifecycleAndFallback();
    std::cout << "[PASS] Stage 14: D3D11 Overlay Input State Machine & Artwork Cache Lifecycle\n";
    return 0;
}
