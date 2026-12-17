#include "audio_source.h"
#include "config.h"
#include "edmp/audio_ring_abi.h"
#include "edmp_engine.h"
#include "imgui_overlay.h"
#include "provider_registry.h"
#include "test_check.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

class MockUiProvider final : public edmp::IMediaProvider {
public:
    MockUiProvider(std::string id, std::string name, std::uint64_t caps)
        : id_(std::move(id)), name_(std::move(name)), caps_(caps) {}

    std::string_view ProviderId() const noexcept override { return id_; }
    std::string_view DisplayName() const noexcept override { return name_; }
    std::uint64_t Capabilities() const noexcept override { return caps_; }
    bool IsConnected() const noexcept override { return true; }

    bool Initialize(const edmp::ProviderInitConfig&) override { return true; }
    std::uint32_t AttachAudioRing(const EdmpSpscRingDesc&) override { return EDMP_PROVIDER_OK; }
    std::uint32_t DetachAudioRing() override { return EDMP_PROVIDER_OK; }
    void Shutdown(bool) noexcept override {}

    bool SendCommand(const EdmpCommand& cmd) noexcept override {
        last_cmd_type = cmd.type;
        ++cmd_count;
        return true;
    }

    bool CopyPlaybackState(edmp::PlaybackStateSnapshot& out,
                           std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.is_playing = true;
        out.position_ms = 30000u;
        out.duration_ms = 180000u;
        out.generation = 1u;
        in_out_gen = 1u;
        return true;
    }

    bool CopyMetadata(edmp::TrackMetadataSnapshot& out, std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.title = "Blue Danube";
        out.artist = "Johann Strauss II";
        out.album = "Imperial Waltzes";
        out.duration_ms = 180000u;
        out.generation = 1u;
        in_out_gen = 1u;
        return true;
    }

    bool CopyAuthState(edmp::AuthStateSnapshot& out, std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.status = edmp::AuthStatus::Authenticated;
        out.account_label = "CMDR Test";
        in_out_gen = 1u;
        return true;
    }

    bool CopyQueue(edmp::QueueSnapshot& out, std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.items = {
            edmp::QueueItemEntry{0u, true, "t1", "Blue Danube", "Johann Strauss II", "", 180000u},
            edmp::QueueItemEntry{1u, false, "t2", "Also sprach Zarathustra", "Richard Strauss", "",
                                 120000u},
        };
        out.generation = 1u;
        in_out_gen = 1u;
        return true;
    }

    bool CopySearchResults(edmp::CatalogListSnapshot&, std::uint64_t&) const override {
        return false;
    }
    bool CopyBrowseResults(edmp::CatalogListSnapshot&, std::uint64_t&) const override {
        return false;
    }
    bool CopyLyrics(edmp::LyricsSnapshot& out, std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.is_synced = true;
        out.source_attribution = "LRCLIB";
        out.lines = {
            {10000u, "Line 1"},
            {25000u, "Line 2"},
            {45000u, "Line 3"},
        };
        out.generation = 1u;
        in_out_gen = 1u;
        return true;
    }
    bool CopyArtwork(edmp::ArtworkSnapshot&, std::uint64_t&) const override { return false; }
    bool CopySettingsSchema(std::vector<edmp::ProviderSettingDesc>& out,
                            std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.clear();
        edmp::ProviderSettingDesc s{};
        s.type = edmp::SettingType::Bool;
        s.key = "mock.norm";
        s.label = "Normalize";
        s.current_value_utf8 = "true";
        out.push_back(s);
        in_out_gen = 1u;
        return true;
    }

    std::uint32_t last_cmd_type = 0u;
    int cmd_count = 0;

private:
    std::string id_;
    std::string name_;
    std::uint64_t caps_;
};

void TestAudioRingAbiAndLegacyIniFailOpen() {
    static_assert(sizeof(edmp::ipc::AudioRingHeader) == 192u, "AudioRingHeader size");
    edmp::InProcessAudioSource src;
    EDMP_CHECK(src.Open(48000u, 256u));
    EDMP_CHECK(src.IsOpen());
    EDMP_CHECK(src.View().IsValid());
    src.SignalStreamReset();
    EDMP_CHECK(src.View().Header()->stream_generation.load(std::memory_order_acquire) == 1u);

    // Legacy [IPC] keys in edmp.ini must parse fail-open without crashing
    const edmp::Config cfg = edmp::ParseConfigString(
        "[General]\n"
        "active_provider=ytm\n"
        "[IPC]\n"
        "enabled=true\n"
        "pipe_name=legacy_ignored\n");
    EDMP_CHECK(cfg.active_provider == "ytm");
}

void TestFindActiveLyricIndex() {
    // Empty lyrics -> -1
    edmp::LyricsSnapshot empty{};
    empty.is_synced = true;
    EDMP_CHECK(edmp::FindActiveLyricIndex(empty, 0u) == -1);
    EDMP_CHECK(edmp::FindActiveLyricIndex(empty, 50000u) == -1);

    // Unsynced lyrics -> always -1
    edmp::LyricsSnapshot unsynced{};
    unsynced.is_synced = false;
    unsynced.lines = {{0u, "Plain line 1"}, {10000u, "Plain line 2"}};
    EDMP_CHECK(edmp::FindActiveLyricIndex(unsynced, 0u) == -1);
    EDMP_CHECK(edmp::FindActiveLyricIndex(unsynced, 15000u) == -1);

    // Synced lyrics covering before-first, exact, middle, duplicate, and after-last
    edmp::LyricsSnapshot synced{};
    synced.is_synced = true;
    synced.lines = {
        {10000u, "First"},
        {20000u, "Second"},
        {20000u, "Second duplicate timestamp"},
        {35000u, "Third"},
    };
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 0u) == -1);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 9999u) == -1);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 10000u) == 0);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 15000u) == 0);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 19999u) == 0);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 20000u) == 2);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 34999u) == 2);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 35000u) == 3);
    EDMP_CHECK(edmp::FindActiveLyricIndex(synced, 999999u) == 3);
}

void TestSeekSliderDragAndCommit() {
    edmp::SeekSliderState seek{};
    const std::uint64_t dur_ms = 200000u;  // 200s

    // Idle state reflects incoming position_ms
    EDMP_CHECK(std::fabs(seek.DisplayValueSec(30000u, dur_ms) - 30.0f) < 1e-4f);
    EDMP_CHECK(!seek.is_dragging);

    // User starts dragging to 90s: active == true must NOT commit seek yet
    auto res = seek.UpdateInteraction(90.0f, true, true, false, dur_ms);
    EDMP_CHECK(!res.has_value());
    EDMP_CHECK(seek.is_dragging);

    // Incoming 250ms playback update (30.25s) must NOT overwrite active drag position (90s)
    EDMP_CHECK(std::fabs(seek.DisplayValueSec(30250u, dur_ms) - 90.0f) < 1e-4f);

    // User continues dragging to 120s
    res = seek.UpdateInteraction(120.0f, true, true, false, dur_ms);
    EDMP_CHECK(!res.has_value());
    EDMP_CHECK(std::fabs(seek.DisplayValueSec(30500u, dur_ms) - 120.0f) < 1e-4f);

    // User releases slider -> commits 120000ms and clears dragging state
    res = seek.UpdateInteraction(120.0f, false, false, true, dur_ms);
    EDMP_CHECK(res.has_value());
    EDMP_CHECK(*res == 120000u);
    EDMP_CHECK(!seek.is_dragging);

    // Single-frame click without sustained drag commits immediately
    res = seek.UpdateInteraction(45.5f, true, false, false, dur_ms);
    EDMP_CHECK(res.has_value());
    EDMP_CHECK(*res == 45500u);

    // Out-of-bounds / NaN / zero-duration guards
    res = seek.UpdateInteraction(999.0f, false, false, true, dur_ms);
    EDMP_CHECK(res.has_value() && *res == dur_ms);
    res = seek.UpdateInteraction(std::numeric_limits<float>::quiet_NaN(), false, false, true,
                                 dur_ms);
    EDMP_CHECK(res.has_value() && *res == 0u);
    res = seek.UpdateInteraction(10.0f, true, false, true, 0u);
    EDMP_CHECK(!res.has_value());

    // Duration formatter sanity
    char buf[24]{};
    edmp::FormatDurationMs(0u, buf, sizeof(buf));
    EDMP_CHECK(std::string(buf) == "0:00");
    edmp::FormatDurationMs(65000u, buf, sizeof(buf));
    EDMP_CHECK(std::string(buf) == "1:05");
    edmp::FormatDurationMs(3661000u, buf, sizeof(buf));
    EDMP_CHECK(std::string(buf) == "1:01:01");
}

void TestDirectImGuiOverlayHeadlessRender() {
    edmp::EdmpEngine engine;
    edmp::ProviderRegistry reg;

    auto rich = std::make_unique<MockUiProvider>(
        "ytm", "YouTube Music",
        EDMP_CAP_SUPPORTS_SEARCH | EDMP_CAP_SUPPORTS_LIBRARY | EDMP_CAP_SUPPORTS_SEEK |
            EDMP_CAP_SUPPORTS_LIKES | EDMP_CAP_SUPPORTS_QUEUE_EDIT | EDMP_CAP_SUPPORTS_LYRICS);
    auto minimal = std::make_unique<MockUiProvider>("minimal", "Minimal", 0u);
    EDMP_CHECK(reg.RegisterProvider(std::move(rich)));
    EDMP_CHECK(reg.RegisterProvider(std::move(minimal)));
    EDMP_CHECK(reg.InitializeAllSync({}, "ytm"));

    // Calling RenderEdmpOverlay without an active ImGui context must be a safe no-op.
    edmp::RenderEdmpOverlay(engine, reg);

#ifdef EDMP_HAS_IMGUI
    ImGuiContext* ctx = ImGui::CreateContext();
    EDMP_CHECK(ctx != nullptr);
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int w = 0;
    int h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

    bool open = true;
    edmp::OverlayRenderContext rctx{};
    rctx.overlay_open = &open;

    // Render across all 3 visual themes cleanly
    for (edmp::UiTheme theme :
         {edmp::UiTheme::YtmDark, edmp::UiTheme::EliteAmber, edmp::UiTheme::Midnight}) {
        engine.SetUiTheme(theme);
        ImGui::NewFrame();
        edmp::RenderEdmpOverlay(engine, reg, &rctx);
        ImGui::EndFrame();
        EDMP_CHECK(open);
    }

    // Switch to minimal provider and render cleanly.
    EDMP_CHECK(reg.SwitchProviderSync("minimal"));
    ImGui::NewFrame();
    edmp::RenderEdmpOverlay(engine, reg, &rctx);
    ImGui::EndFrame();

    ImGui::DestroyContext(ctx);
#endif

    reg.ShutdownAll(false);
}

}  // namespace

int main() {
    TestAudioRingAbiAndLegacyIniFailOpen();
    TestFindActiveLyricIndex();
    TestSeekSliderDragAndCommit();
    TestDirectImGuiOverlayHeadlessRender();
    std::cout << "[PASS] Stage 4: AudioRing ABI, Synced Lyrics, Seek Slider & YTM Dear ImGui Overlay\n";
    return 0;
}
