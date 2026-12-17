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

#include <cstring>
#include <iostream>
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
        out.duration_ms = 180000u;
        out.generation = 1u;
        in_out_gen = 1u;
        return true;
    }

    bool CopyAuthState(edmp::AuthStateSnapshot& out, std::uint64_t& in_out_gen) const override {
        if (in_out_gen == 1u) return false;
        out.status = edmp::AuthStatus::Authenticated;
        in_out_gen = 1u;
        return true;
    }

    bool CopyQueue(edmp::QueueSnapshot&, std::uint64_t&) const override { return false; }
    bool CopySearchResults(edmp::CatalogListSnapshot&, std::uint64_t&) const override {
        return false;
    }
    bool CopyBrowseResults(edmp::CatalogListSnapshot&, std::uint64_t&) const override {
        return false;
    }
    bool CopyLyrics(edmp::LyricsSnapshot&, std::uint64_t&) const override { return false; }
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

void TestDirectImGuiOverlayHeadlessRender() {
    edmp::EdmpEngine engine;
    edmp::ProviderRegistry reg;

    auto rich = std::make_unique<MockUiProvider>(
        "ytm", "YouTube Music",
        EDMP_CAP_SUPPORTS_SEARCH | EDMP_CAP_SUPPORTS_LIBRARY | EDMP_CAP_SUPPORTS_SEEK |
            EDMP_CAP_SUPPORTS_LIKES);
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

    ImGui::NewFrame();
    edmp::RenderEdmpOverlay(engine, reg, &rctx);
    ImGui::EndFrame();
    EDMP_CHECK(open);

    // Switch to minimal provider and render another frame cleanly.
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
    TestDirectImGuiOverlayHeadlessRender();
    std::cout << "[PASS] Stage 4: AudioRing ABI, Legacy INI Fail-Open & Direct Dear ImGui Overlay\n";
    return 0;
}
