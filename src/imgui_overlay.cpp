#include "imgui_overlay.h"
#include "wwise_recon.h"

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

void RenderEdmpUi(const EdpeUiApi* ui, EdmpEngine& engine, IpcControlServer& control) {
    if (!ValidateUiApi(ui)) {
        return;
    }

    thread_local TrackMetadata meta{};
    control.CopyLatestMetadata(meta);
    const bool connected = control.IsClientConnected();
    const TelemetrySnapshot snap = engine.GetTelemetrySnapshot(connected);

    char line[256]{};

    if (snap.active_bus_count > 1u) {
        std::snprintf(line, sizeof(line), "IPC: %s | Engine: %s | Buses: %u active | PlayingID: %u",
                      connected ? "Connected (ytm-rs)" : "Disconnected",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      snap.active_bus_count, snap.playing_id);
    } else if (snap.active_bus_count == 0u) {
        std::snprintf(line, sizeof(line), "IPC: %s | Engine: %s | Bus: none | PlayingID: %u",
                      connected ? "Connected (ytm-rs)" : "Disconnected",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      snap.playing_id);
    } else {
        std::snprintf(line, sizeof(line), "IPC: %s | Engine: %s | Bus: %s | PlayingID: %u",
                      connected ? "Connected (ytm-rs)" : "Disconnected",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      RoutingModeToString(snap.routing_mode), snap.playing_id);
    }
    ui->text(line);

    if (snap.listener_bound) {
        std::snprintf(line, sizeof(line), "Listener: Bound (0x%llx) | Render: %s | OutRate: %u Hz",
                      static_cast<unsigned long long>(snap.bound_listener_id),
                      AudioRenderStateToString(snap.render_state), snap.output_sample_rate);
    } else {
        std::snprintf(line, sizeof(line), "Listener: Default/Unbound | Render: %s | OutRate: %u Hz",
                      AudioRenderStateToString(snap.render_state), snap.output_sample_rate);
    }
    ui->text(line);

    std::snprintf(line, sizeof(line),
                  "Wwise Plugin: createP=%llu createParam=%llu pInit=%llu info=%llu term=%llu",
                  static_cast<unsigned long long>(snap.create_plugin_calls),
                  static_cast<unsigned long long>(snap.create_param_calls),
                  static_cast<unsigned long long>(snap.param_init_calls),
                  static_cast<unsigned long long>(snap.get_plugin_info_calls),
                  static_cast<unsigned long long>(snap.term_calls));
    ui->text(line);

    std::snprintf(line, sizeof(line),
                  "Wwise RT: init=%llu exec=%llu frames=%llu underruns=%llu peak=%.3f",
                  static_cast<unsigned long long>(snap.init_calls),
                  static_cast<unsigned long long>(snap.execute_calls),
                  static_cast<unsigned long long>(snap.frames_read),
                  static_cast<unsigned long long>(snap.underruns),
                  static_cast<double>(snap.last_peak_abs));
    ui->text(line);

    if (snap.ring_valid) {
        std::snprintf(line, sizeof(line),
                      "SHM Ring: avail=%u write=%llu read=%llu flags=0x%x srcRate=%u Hz",
                      snap.ring_available_frames,
                      static_cast<unsigned long long>(snap.ring_write_idx),
                      static_cast<unsigned long long>(snap.ring_read_idx), snap.ring_flags,
                      snap.ring_producer_sample_rate);
        ui->text(line);
    } else {
        ui->textDisabled("SHM Ring: not mapped");
    }

    ui->separator();

    if (!meta.title.empty()) {
        std::snprintf(line, sizeof(line), "Track: %s", meta.title.c_str());
        ui->text(line);
        if (!meta.artist.empty()) {
            std::snprintf(line, sizeof(line), "Artist: %s", meta.artist.c_str());
            ui->text(line);
        }
        const unsigned long long pos_s = meta.position_ms / 1000ULL;
        const unsigned long long dur_s = meta.duration_ms / 1000ULL;
        std::snprintf(line, sizeof(line), "State: %s (%llu:%02llu / %llu:%02llu)",
                      PlaybackStateToString(meta.state), pos_s / 60ULL, pos_s % 60ULL,
                      dur_s / 60ULL, dur_s % 60ULL);
        ui->text(line);
    } else {
        ui->textDisabled("No active track metadata from ytm-rs");
    }

    if (ui->button("Prev##edmp_prev")) {
        control.EnqueueCommand({ControlCommandType::Prev, 0, 0.0f, {}});
    }
    ui->sameLine();
    if (ui->button(meta.state == PlaybackState::Playing ? "Pause##edmp_pp" : "Play##edmp_pp")) {
        control.EnqueueCommand({ControlCommandType::PlayPause, 0, 0.0f, {}});
    }
    ui->sameLine();
    if (ui->button("Next##edmp_next")) {
        control.EnqueueCommand({ControlCommandType::Next, 0, 0.0f, {}});
    }

    float vol = GetGlobalAudioState().volume.load(std::memory_order_relaxed);
    if (ui->sliderFloat("Master Volume##edmp_vol", &vol, 0.0f, 1.0f, "%.2f")) {
        engine.SetVolumeLocal(vol, GetGlobalAudioState().current_time_ms.load(std::memory_order_relaxed));
        control.EnqueueCommand({ControlCommandType::SetVolume, 0, vol, {}});
    }

    bool tone = snap.debug_tone_enabled;
    if (ui->checkbox("440 Hz Debug Tone##edmp_tone", &tone)) {
        engine.SetDebugTestTone(tone);
    }
    ui->sameLine();
    if (ui->button("Restart Voice / Re-bind Listener##edmp_restart")) {
        engine.RebindAndRestartVoice(WwiseRecon::CapturedListenerId());
    }

    ui->separator();
    bool direct_enabled = snap.bus_enabled[0];
    if (ui->checkbox("Direct (Dry / Exclusive)##edmp_bus_direct", &direct_enabled)) {
        engine.SetBusEnabled(RoutingMode::Direct, direct_enabled);
        control.EnqueueCommand({ControlCommandType::StatusUpdate, 0, 0.0f,
                                RoutingModeToString(engine.ActiveRoutingMode())});
    }
    bool auto_ctx = snap.auto_context_transitions;
    if (ui->checkbox("Auto Context Transitions (Cockpit <-> Suit)##edmp_auto_ctx", &auto_ctx)) {
        engine.SetAutoContextTransitions(auto_ctx);
    }
    std::snprintf(line, sizeof(line), "Player Context: %s",
                  PlayerContextToString(snap.player_context));
    ui->textDisabled(line);

    static constexpr const char* kBusLabels[kRoutingModeCount] = {
        "Direct",
        "Music",
        "GalNet (Voice_Ship)",
        "Cockpit (Ambience)",
        "Radio (Voice_ATC)",
        "Audio Logs (Voice_Logs)",
        "Station PA (Voice_Starport)",
        "Suit (Voice_Suit)",
    };

    const bool direct_active = snap.bus_enabled[0];
    const bool has_disabled_scope = HasUiDisabledScope(ui);
    if (direct_active && has_disabled_scope) {
        ui->beginDisabled(true);
    }

    for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
        const auto mode = static_cast<RoutingMode>(i);
        if (direct_active && !has_disabled_scope) {
            ui->textDisabled(kBusLabels[i]);
            std::snprintf(line, sizeof(line),
                          "  [%c] Enable | Volume: %.2f | Reverberation: %.2f",
                          snap.bus_enabled[i] ? 'x' : ' ',
                          static_cast<double>(snap.bus_volume[i]),
                          static_cast<double>(snap.bus_reverb[i]));
            ui->textDisabled(line);
            continue;
        }

        const bool standby = !direct_active && snap.bus_enabled[i] &&
                             snap.bus_volume[i] > 0.001f && snap.bus_effective_gain[i] < 0.001f;
        if (standby) {
            std::snprintf(line, sizeof(line), "%s (standby)", kBusLabels[i]);
            ui->textDisabled(line);
        } else {
            ui->text(kBusLabels[i]);
        }

        bool bus_en = snap.bus_enabled[i];
        char cb_label[48]{};
        std::snprintf(cb_label, sizeof(cb_label), "Enable##edmp_bus_en_%zu", i);
        if (ui->checkbox(cb_label, &bus_en) && !direct_active) {
            engine.SetBusEnabled(mode, bus_en);
            control.EnqueueCommand({ControlCommandType::StatusUpdate, 0, 0.0f,
                                    RoutingModeToString(engine.ActiveRoutingMode())});
        }
        ui->sameLine();
        float bus_vol = snap.bus_volume[i];
        char sl_label[48]{};
        std::snprintf(sl_label, sizeof(sl_label), "Volume##edmp_bus_vol_%zu", i);
        if (ui->sliderFloat(sl_label, &bus_vol, 0.0f, 1.0f, "%.2f") && !direct_active) {
            engine.SetBusVolume(mode, bus_vol);
        }

        float bus_rev = snap.bus_reverb[i];
        char rev_label[56]{};
        std::snprintf(rev_label, sizeof(rev_label), "Reverberation##edmp_bus_rev_%zu", i);
        if (ui->sliderFloat(rev_label, &bus_rev, 0.0f, 1.0f, "%.2f") && !direct_active) {
            engine.SetBusReverb(mode, bus_rev);
        }
    }

    if (direct_active && has_disabled_scope) {
        ui->endDisabled();
    }

    ui->separator();
    bool auto_env = snap.auto_env_reverb_enabled;
    if (ui->checkbox("Auto Game Reverb (AuxBus)##edmp_auto_env", &auto_env)) {
        engine.SetAutoEnvReverbEnabled(auto_env);
    }

    bool has_spatial_bus = false;
    if (!snap.bus_enabled[0]) {
        for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
            if (snap.bus_enabled[i] && snap.bus_reverb[i] > 0.001f) {
                has_spatial_bus = true;
                break;
            }
        }
    }

    if (snap.aux_send_enabled) {
        std::snprintf(line, sizeof(line), "Env Reverb: Manual Override (0x%08x @ %.2f)",
                      snap.aux_bus_id, static_cast<double>(snap.aux_send_gain));
        ui->text(line);
    } else if (snap.auto_env_active_count > 1u && has_spatial_bus) {
        int pos = std::snprintf(line, sizeof(line), "Env Reverb: %u AuxBuses (",
                                snap.auto_env_active_count);
        const std::uint32_t count =
            (snap.auto_env_active_count <= 4u) ? snap.auto_env_active_count : 4u;
        for (std::uint32_t i = 0u;
             i < count && pos > 0 && static_cast<std::size_t>(pos) < sizeof(line); ++i) {
            const int n = std::snprintf(
                line + pos, sizeof(line) - static_cast<std::size_t>(pos), "%s0x%08x@%.2f",
                (i > 0u) ? " + " : "", snap.auto_env_active_sends[i].aux_bus_id,
                static_cast<double>(snap.auto_env_active_sends[i].gain));
            if (n < 0) {
                break;
            }
            pos += n;
        }
        if (pos > 0 && static_cast<std::size_t>(pos) < sizeof(line)) {
            std::snprintf(line + pos, sizeof(line) - static_cast<std::size_t>(pos), ", sum=%.2f)",
                          static_cast<double>(snap.auto_env_active_gain));
        }
        ui->text(line);
    } else if (snap.auto_env_active_bus_id != 0u && has_spatial_bus) {
        std::snprintf(line, sizeof(line), "Env Reverb: Active AuxBus 0x%08x (gain=%.2f)",
                      snap.auto_env_active_bus_id,
                      static_cast<double>(snap.auto_env_active_gain));
        ui->text(line);
    } else {
        ui->textDisabled("Env Reverb: Idle / Dry (Direct/Music)");
    }

    bool vac_enabled = snap.vacuum_filter_enabled;
    bool duck_enabled = snap.covas_ducking_enabled;
    float duck_gain = snap.covas_ducking_gain;
    bool dyn_changed = false;
    if (ui->checkbox("Canopy Vacuum LPF##edmp_vac", &vac_enabled)) {
        dyn_changed = true;
    }
    ui->sameLine();
    if (ui->checkbox("COVAS Voice Ducking##edmp_duck", &duck_enabled)) {
        dyn_changed = true;
    }
    if (ui->sliderFloat("Ducking Gain##edmp_duck_gain", &duck_gain, 0.15f, 1.00f, "%.2f")) {
        dyn_changed = true;
    }
    if (dyn_changed) {
        engine.SetDynamicEffects(vac_enabled, duck_enabled, duck_gain);
    }

    bool spatial_3d = snap.spatial_3d_enabled;
    if (ui->checkbox("3D Cockpit Speaker##edmp_3d", &spatial_3d)) {
        engine.SetSpatial3D(spatial_3d, snap.emitter_offset_x, snap.emitter_offset_y,
                            snap.emitter_offset_z);
    }

    std::snprintf(line, sizeof(line),
                  "DSP Live: vac=%.2f lpf=%.0f Hz duck=%.2f helmet=%s 3D=%s",
                  static_cast<double>(snap.active_vacuum_depth),
                  static_cast<double>(snap.active_lpf_cutoff_hz),
                  static_cast<double>(snap.active_duck_gain),
                  snap.helmet_on ? "On" : "Off",
                  snap.spatial_3d_enabled ? "On" : "Off");
    ui->text(line);

    ui->separator();
    static constexpr std::uint32_t kCapturedAuxBuses[4] = {
        0x31e1f146u, 0x78be7a6bu, 0x64f359ccu, 0x3a912abcu,
    };
    static const char* kCapturedAuxLabels[4] = {
        "0x31e1f146", "0x78be7a6b", "0x64f359cc", "0x3a912abc",
    };
    int aux_idx = 0;
    for (int i = 0; i < 4; ++i) {
        if (snap.aux_bus_id == kCapturedAuxBuses[i]) {
            aux_idx = i;
            break;
        }
    }
    bool aux_enabled = snap.aux_send_enabled;
    float aux_gain = snap.aux_send_gain;
    bool aux_changed = false;
    if (ui->checkbox("Manual AuxBus Override##edmp_aux_en", &aux_enabled)) {
        aux_changed = true;
    }
    if (ui->combo("AuxBus ID##edmp_aux_id", &aux_idx, kCapturedAuxLabels, 4)) {
        if (aux_enabled) {
            aux_changed = true;
        }
    }
    if (ui->sliderFloat("AuxBus Gain##edmp_aux_gain", &aux_gain, 0.0f, 1.0f, "%.2f")) {
        if (aux_enabled) {
            aux_changed = true;
        }
    }
    if (aux_changed) {
        const std::uint32_t selected_bus = kCapturedAuxBuses[(aux_idx >= 0 && aux_idx < 4) ? aux_idx : 0];
        engine.SetExperimentalAuxSend(aux_enabled, selected_bus, aux_gain);
    }
}

void RenderEdmpImGuiTab(EdmpEngine& engine, IpcControlServer& control) {
#ifdef EDMP_HAS_IMGUI
    static const EdpeUiApi kDirectImGuiApi{
        EDPE_UI_API_VERSION_V2,
        [](const char* text) {
            if (text) ImGui::TextUnformatted(text);
        },
        [](const char* text) {
            if (text) ImGui::TextDisabled("%s", text);
        },
        []() { ImGui::Separator(); },
        []() { ImGui::SameLine(); },
        [](const char* label) { return label ? ImGui::Button(label) : false; },
        [](const char* label, bool* value) {
            return (label && value) ? ImGui::Checkbox(label, value) : false;
        },
        [](const char* label, float* value, float minVal, float maxVal, const char* fmt) {
            return (label && value)
                       ? ImGui::SliderFloat(label, value, minVal, maxVal, fmt ? fmt : "%.2f")
                       : false;
        },
        [](const char* label, int* currentItem, const char* const* items, int itemsCount) {
            return (label && currentItem && items && itemsCount > 0)
                       ? ImGui::Combo(label, currentItem, items, itemsCount)
                       : false;
        },
        [](bool disabled) { ImGui::BeginDisabled(disabled); },
        []() { ImGui::EndDisabled(); },
    };
    RenderEdmpUi(&kDirectImGuiApi, engine, control);
#else
    (void)engine;
    (void)control;
#endif
}

}  // namespace edmp
