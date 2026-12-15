#include "imgui_overlay.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

#include <cstdio>

namespace edmp {

void SetImGuiContext(void* imgui_ctx) noexcept {
#ifdef EDMP_HAS_IMGUI
    if (imgui_ctx) {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(imgui_ctx));
    }
#else
    (void)imgui_ctx;
#endif
}

void RenderEdmpImGuiTab(EdmpEngine& engine, IpcControlServer& control) {
#ifdef EDMP_HAS_IMGUI
    const TrackMetadata meta = control.LatestMetadata();
    const bool connected = control.IsClientConnected();

    ImGui::Text("IPC Status: %s", connected ? "Connected (ytm-rs)" : "Disconnected");
    ImGui::Text("Active Bus: %s", RoutingModeToString(engine.ActiveRoutingMode()));

    if (!meta.title.empty()) {
        ImGui::Text("Track: %s", meta.title.c_str());
        if (!meta.artist.empty()) {
            ImGui::Text("Artist: %s", meta.artist.c_str());
        }
        if (!meta.album.empty()) {
            ImGui::Text("Album: %s", meta.album.c_str());
        }
        const unsigned long long pos_s = meta.position_ms / 1000ULL;
        const unsigned long long dur_s = meta.duration_ms / 1000ULL;
        ImGui::Text("State: %s (%llu:%02llu / %llu:%02llu)",
                    PlaybackStateToString(meta.state), pos_s / 60ULL, pos_s % 60ULL,
                    dur_s / 60ULL, dur_s % 60ULL);
    } else {
        ImGui::TextDisabled("No active track metadata from ytm-rs");
    }

    if (ImGui::Button("Prev")) {
        control.EnqueueCommand({ControlCommandType::Prev, 0, 0.0f, {}});
    }
    ImGui::SameLine();
    if (ImGui::Button(meta.state == PlaybackState::Playing ? "Pause" : "Play")) {
        control.EnqueueCommand({ControlCommandType::PlayPause, 0, 0.0f, {}});
    }
    ImGui::SameLine();
    if (ImGui::Button("Next")) {
        control.EnqueueCommand({ControlCommandType::Next, 0, 0.0f, {}});
    }

    float vol = GetGlobalAudioState().volume.load(std::memory_order_relaxed);
    if (ImGui::SliderFloat("Volume", &vol, 0.0f, 1.0f, "%.2f")) {
        engine.SetVolume(vol);
        control.EnqueueCommand({ControlCommandType::SetVolume, 0, vol, {}});
    }

    const char* modes[] = {"Direct", "Music", "GalNet", "Cockpit"};
    int current_mode = static_cast<int>(engine.ActiveRoutingMode());
    if (ImGui::Combo("Bus Mode", &current_mode, modes, 4)) {
        const auto next_mode = static_cast<RoutingMode>(current_mode);
        engine.SetRoutingMode(next_mode);
        control.EnqueueCommand(
            {ControlCommandType::StatusUpdate, 0, 0.0f, RoutingModeToString(engine.ActiveRoutingMode())});
    }

    bool tone = GetGlobalAudioState().debug_test_tone.load(std::memory_order_relaxed);
    if (ImGui::Checkbox("440 Hz Debug Tone", &tone)) {
        engine.SetDebugTestTone(tone);
    }
#else
    (void)engine;
    (void)control;
#endif
}

}  // namespace edmp
