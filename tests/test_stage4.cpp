#include "audio_source.h"
#include "config.h"
#include "edmp/audio_ring_abi.h"
#include "edmp_engine.h"
#include "edpe_plugin_abi.h"
#include "imgui_overlay.h"
#include "provider_registry.h"
#include "test_check.h"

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

struct V3UiRecorder {
    std::vector<std::string> tabs;
    std::vector<std::string> texts;
    int input_calls = 0;
    int button_calls = 0;
};

V3UiRecorder* g_rec = nullptr;

void RecText(const char* s) {
    if (g_rec && s) g_rec->texts.emplace_back(s);
}
void RecTextDisabled(const char* s) {
    if (g_rec && s) g_rec->texts.emplace_back(s);
}
void RecSep() {}
void RecSameLine() {}
bool RecButton(const char*) {
    if (g_rec) ++g_rec->button_calls;
    return false;
}
bool RecCheckbox(const char*, bool*) { return false; }
bool RecSliderFloat(const char*, float*, float, float, const char*) { return false; }
bool RecCombo(const char*, int*, const char* const*, int) { return false; }
void RecBeginDisabled(bool) {}
void RecEndDisabled() {}
bool RecInputText(const char*, char*, std::size_t) {
    if (g_rec) ++g_rec->input_calls;
    return false;
}
bool RecBeginTabBar(const char*) { return true; }
void RecEndTabBar() {}
bool RecBeginTabItem(const char* lbl) {
    if (g_rec && lbl) g_rec->tabs.emplace_back(lbl);
    return true;
}
void RecEndTabItem() {}
bool RecBeginChild(const char*, float, float, bool) { return true; }
void RecEndChild() {}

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

void TestCapabilityDrivenV3UiTabs() {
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

    EdpeUiApi ui_v3{};
    ui_v3.uiAbiVersion = EDPE_UI_API_VERSION_V3;
    ui_v3.text = &RecText;
    ui_v3.textDisabled = &RecTextDisabled;
    ui_v3.separator = &RecSep;
    ui_v3.sameLine = &RecSameLine;
    ui_v3.button = &RecButton;
    ui_v3.checkbox = &RecCheckbox;
    ui_v3.sliderFloat = &RecSliderFloat;
    ui_v3.combo = &RecCombo;
    ui_v3.beginDisabled = &RecBeginDisabled;
    ui_v3.endDisabled = &RecEndDisabled;
    ui_v3.inputText = &RecInputText;
    ui_v3.beginTabBar = &RecBeginTabBar;
    ui_v3.endTabBar = &RecEndTabBar;
    ui_v3.beginTabItem = &RecBeginTabItem;
    ui_v3.endTabItem = &RecEndTabItem;
    ui_v3.beginChild = &RecBeginChild;
    ui_v3.endChild = &RecEndChild;
    EDMP_CHECK(edmp::ValidateUiApi(&ui_v3));

    V3UiRecorder rec1{};
    g_rec = &rec1;
    edmp::RenderEdmpUi(&ui_v3, engine, reg);
    bool has_search = false;
    bool has_library = false;
    bool has_settings = false;
    for (const auto& t : rec1.tabs) {
        if (t.find("Search") != std::string::npos) has_search = true;
        if (t.find("Library") != std::string::npos) has_library = true;
        if (t.find("Provider Settings") != std::string::npos) has_settings = true;
    }
    EDMP_CHECK(has_search);
    EDMP_CHECK(has_library);
    EDMP_CHECK(has_settings);
    EDMP_CHECK(rec1.input_calls >= 1);

    // Switch to minimal provider (no Search / no Library capabilities) -> tabs must be hidden
    EDMP_CHECK(reg.SwitchProviderSync("minimal"));
    V3UiRecorder rec2{};
    g_rec = &rec2;
    edmp::RenderEdmpUi(&ui_v3, engine, reg);
    bool min_has_search = false;
    bool min_has_library = false;
    for (const auto& t : rec2.tabs) {
        if (t.find("Search") != std::string::npos) min_has_search = true;
        if (t.find("Library") != std::string::npos) min_has_library = true;
    }
    EDMP_CHECK(!min_has_search);
    EDMP_CHECK(!min_has_library);

    g_rec = nullptr;
    reg.ShutdownAll(false);
}

}  // namespace

int main() {
    TestAudioRingAbiAndLegacyIniFailOpen();
    TestCapabilityDrivenV3UiTabs();
    std::cout << "[PASS] Stage 4 (Phase 5.3): AudioRing ABI, Legacy INI Fail-Open & Capability-Driven UI v3\n";
    return 0;
}
