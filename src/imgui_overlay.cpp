#include "imgui_overlay.h"
#include "wwise_recon.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace edmp {

namespace {

struct UiProviderCache {
    const IMediaProvider* last_provider = nullptr;
    std::uint64_t pb_gen = 0u;
    std::uint64_t meta_gen = 0u;
    std::uint64_t auth_gen = 0u;
    std::uint64_t queue_gen = 0u;
    std::uint64_t search_gen = 0u;
    std::uint64_t browse_gen = 0u;
    std::uint64_t lyrics_gen = 0u;
    std::uint64_t settings_gen = 0u;

    PlaybackStateSnapshot pb{};
    TrackMetadataSnapshot meta{};
    AuthStateSnapshot auth{};
    QueueSnapshot queue{};
    CatalogListSnapshot search{};
    CatalogListSnapshot browse{};
    LyricsSnapshot lyrics{};
    std::vector<ProviderSettingDesc> settings{};

    char search_buf[256]{};
    char token_buf[512]{};
    int search_filter_idx = 0;
    std::uint64_t next_request_gen = 1u;

    void ResetForProvider(const IMediaProvider* p) {
        if (last_provider == p) {
            return;
        }
        last_provider = p;
        pb_gen = meta_gen = auth_gen = queue_gen = 0u;
        search_gen = browse_gen = lyrics_gen = settings_gen = 0u;
        pb = {};
        meta = {};
        auth = {};
        queue = {};
        search = {};
        browse = {};
        lyrics = {};
        settings.clear();
    }
};

void RenderAudioAndSpatialSection(const EdpeUiApi* ui, EdmpEngine& engine,
                                  const TelemetrySnapshot& snap) {
    char line[256]{};
    bool tone = snap.debug_tone_enabled;
    if (ui->checkbox("440 Hz Debug Tone##edmp_tone", &tone)) {
        engine.SetDebugTestTone(tone);
    }
    ui->sameLine();
    if (ui->button("Restart Voice / Re-bind Listener##edmp_restart")) {
        engine.RebindAndRestartVoice(WwiseRecon::CapturedListenerId());
    }

    ui->separator();
    bool auto_ctx = snap.auto_context_transitions;
    if (ui->checkbox("Auto Context Transitions (Menu / Cockpit / Suit / Station)##edmp_auto_ctx",
                     &auto_ctx)) {
        engine.SetAutoContextTransitions(auto_ctx);
    }
    std::snprintf(line, sizeof(line), "Player Context: %s%s",
                  PlayerContextToString(snap.player_context),
                  snap.game_music_muted ? " [In-Game Music Muted]" : "");
    ui->textDisabled(line);

    static constexpr const char* kBusLabels[kRoutingModeCount] = {
        "Music (Main Menu / Dry)",
        "GalNet (Voice_Ship)",
        "Cockpit (Ambience)",
        "Radio (Voice_ATC)",
        "Audio Logs (Voice_Logs)",
        "Station PA (Voice_Starport)",
        "Suit (Voice_Suit)",
    };

    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        const auto mode = static_cast<RoutingMode>(i);
        const bool standby = snap.bus_enabled[i] && snap.bus_volume[i] > 0.001f &&
                             snap.bus_effective_gain[i] <= 0.0f;
        if (standby) {
            std::snprintf(line, sizeof(line), "%s (standby)", kBusLabels[i]);
            ui->textDisabled(line);
        } else {
            ui->text(kBusLabels[i]);
        }

        bool bus_en = snap.bus_enabled[i];
        char cb_label[48]{};
        std::snprintf(cb_label, sizeof(cb_label), "Enable##edmp_bus_en_%zu", i);
        if (ui->checkbox(cb_label, &bus_en)) {
            engine.SetBusEnabled(mode, bus_en);
        }
        ui->sameLine();
        float bus_vol = snap.bus_volume[i];
        char sl_label[48]{};
        std::snprintf(sl_label, sizeof(sl_label), "Volume##edmp_bus_vol_%zu", i);
        if (ui->sliderFloat(sl_label, &bus_vol, 0.0f, 1.0f, "%.2f")) {
            engine.SetBusVolume(mode, bus_vol);
        }

        float bus_rev = snap.bus_reverb[i];
        char rev_label[56]{};
        std::snprintf(rev_label, sizeof(rev_label), "Reverberation##edmp_bus_rev_%zu", i);
        if (ui->sliderFloat(rev_label, &bus_rev, 0.0f, 1.0f, "%.2f")) {
            engine.SetBusReverb(mode, bus_rev);
        }
    }

    ui->separator();
    bool auto_env = snap.auto_env_reverb_enabled;
    if (ui->checkbox("Auto Game Reverb (AuxBus)##edmp_auto_env", &auto_env)) {
        engine.SetAutoEnvReverbEnabled(auto_env);
    }

    bool has_spatial_bus = false;
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        if (snap.bus_enabled[i] && snap.bus_reverb[i] > 0.001f) {
            has_spatial_bus = true;
            break;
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
        ui->textDisabled("Env Reverb: Idle / Dry (Music)");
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

    static const char* kSpatialModeLabels[5] = {
        "Off (2D Stereo)",
        "Cockpit Stereo L/R (3D)",
        "Virtual 6-Speaker Surround (5.1)",
        "Virtual 8-Speaker Surround (7.1)",
        "Virtual 10-Speaker Surround (9.1)",
    };
    int spatial_mode_idx = static_cast<int>(snap.cockpit_spatial_mode);
    if (spatial_mode_idx < 0 || spatial_mode_idx > 4) {
        spatial_mode_idx = 0;
    }
    if (ui->combo("Cockpit Spatial##edmp_cockpit_spatial", &spatial_mode_idx,
                  kSpatialModeLabels, 5)) {
        engine.SetCockpitSpatialMode(static_cast<CockpitSpatialMode>(spatial_mode_idx));
    }

    static const char* kShipClassLabels[4] = {
        "Auto (Journal)",
        "Compact (Fighter)",
        "Medium",
        "Wide (Bridge)",
    };
    int ship_class_idx = static_cast<int>(snap.cockpit_ship_class_setting);
    if (ship_class_idx < 0 || ship_class_idx > 3) {
        ship_class_idx = 0;
    }
    if (ui->combo("Cockpit Size##edmp_ship_class", &ship_class_idx, kShipClassLabels, 4)) {
        engine.SetCockpitShipClass(static_cast<ShipClassSetting>(ship_class_idx));
    }

    if (snap.active_cockpit_spatial_mode != CockpitSpatialMode::Off) {
        if (snap.cockpit_anchor_kind == CockpitAnchorKind::ShipFrame &&
            snap.cockpit_anchor_go != wwise::AK_INVALID_GAME_OBJECT) {
            std::snprintf(
                line, sizeof(line),
                "Spatial Live: %s (%u voices) | Ship: %s | Anchor: ShipFrame (0x%llx)",
                CockpitSpatialModeToString(snap.active_cockpit_spatial_mode),
                snap.spatial_voice_count, ShipClassToString(snap.effective_ship_class),
                static_cast<unsigned long long>(snap.cockpit_anchor_go));
        } else {
            std::snprintf(line, sizeof(line),
                          "Spatial Live: %s (%u voices) | Ship: %s | Anchor: %s",
                          CockpitSpatialModeToString(snap.active_cockpit_spatial_mode),
                          snap.spatial_voice_count, ShipClassToString(snap.effective_ship_class),
                          CockpitAnchorKindToString(snap.cockpit_anchor_kind));
        }
        ui->text(line);
    } else if (snap.cockpit_spatial_mode != CockpitSpatialMode::Off) {
        ui->textDisabled("Spatial Standby: enable Cockpit bus to activate");
    } else {
        bool spatial_3d = snap.spatial_3d_enabled;
        if (ui->checkbox("Legacy 3D Offset##edmp_3d", &spatial_3d)) {
            engine.SetSpatial3D(spatial_3d, snap.emitter_offset_x, snap.emitter_offset_y,
                                snap.emitter_offset_z);
        }
    }

    std::snprintf(line, sizeof(line),
                  "DSP Live: vac=%.2f lpf=%.0f Hz duck=%.2f helmet=%s 3D=%s",
                  static_cast<double>(snap.active_vacuum_depth),
                  static_cast<double>(snap.active_lpf_cutoff_hz),
                  static_cast<double>(snap.active_duck_gain),
                  snap.helmet_on ? "On" : "Off",
                  (snap.active_cockpit_spatial_mode != CockpitSpatialMode::Off ||
                   snap.spatial_3d_enabled)
                      ? "On"
                      : "Off");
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

    ui->separator();
    thread_local bool auditor_ui_enabled = false;
    thread_local int auditor_filter_idx = 0;
    thread_local wwise::AkGameObjectID auditor_selected_go = wwise::AK_INVALID_GAME_OBJECT;
    thread_local std::size_t auditor_last_dump_count = 0u;
    thread_local bool auditor_dump_done = false;
    thread_local bool auditor_bkhd_armed = false;

    bool hijack_en = snap.hijack_enabled;
    if (ui->checkbox("Auto-Hijack In-Game Players (Bar 0xa64a30a2)##edmp_hijack_en",
                     &hijack_en)) {
        engine.SetHijackEnabled(hijack_en);
    }
    if (snap.hijack_active_count > 0u) {
        std::snprintf(line, sizeof(line), "Hijack Active: %u (0x%llx -> 0x%llx)",
                      snap.hijack_active_count,
                      static_cast<unsigned long long>(snap.hijack_first_orig_go),
                      static_cast<unsigned long long>(snap.hijack_first_shadow_go));
        ui->text(line);
    } else {
        ui->textDisabled("Hijack Active: 0");
    }

    ui->separator();
    if (ui->checkbox("Enable Live Source Auditor##edmp_auditor_en", &auditor_ui_enabled)) {
        if (!auditor_ui_enabled && WwiseRecon::Auditor().HasActiveOverrides()) {
            WwiseRecon::Auditor().ResetAll();
        }
    }
    if (!auditor_ui_enabled) {
        if (WwiseRecon::Auditor().HasActiveOverrides()) {
            ui->sameLine();
            if (ui->button("Reset All##edmp_aud_reset_quick")) {
                engine.AuditorResetAll();
            }
        }
        return;
    }

    static const char* kFilterLabels[3] = {
        "Nearby <25m",
        "Recent Events",
        "All",
    };
    if (auditor_filter_idx < 0 || auditor_filter_idx > 2) {
        auditor_filter_idx = 0;
    }
    (void)ui->combo("Source Filter##edmp_aud_filter", &auditor_filter_idx, kFilterLabels, 3);

    const auto filter_mode = static_cast<AuditorFilterMode>(auditor_filter_idx);
    const AuditorUiSnapshot aud = engine.GetAuditorSnapshot(filter_mode, 64u);

    if (aud.solo_active || aud.muted_count > 0u || aud.bring_active || aud.ping_active) {
        std::snprintf(line, sizeof(line),
                      "Auditor: reg=%zu shown=%zu | ACTIVE:%s%s%s%s | Watchdog: %.0fs",
                      aud.total_registered, aud.items.size(),
                      aud.solo_active ? " SOLO" : "",
                      aud.muted_count > 0u ? " MUTE" : "",
                      aud.bring_active ? " BRING" : "",
                      aud.ping_active ? " PING" : "",
                      static_cast<double>(aud.watchdog_remaining_sec));
        ui->text(line);
    } else {
        std::snprintf(line, sizeof(line),
                      "Auditor: reg=%zu shown=%zu | Listener=0x%llx (%s)",
                      aud.total_registered, aud.items.size(),
                      static_cast<unsigned long long>(aud.listener_id),
                      aud.listener_valid ? "valid" : "waiting");
        ui->textDisabled(line);
    }

    int sel_idx = 0;
    const bool has_items = !aud.items.empty();
    if (has_items) {
        bool found_prev = false;
        for (std::size_t i = 0u; i < aud.items.size(); ++i) {
            if (aud.items[i].game_obj == auditor_selected_go) {
                sel_idx = static_cast<int>(i);
                found_prev = true;
                break;
            }
        }
        if (!found_prev) {
            auditor_selected_go = aud.items[0].game_obj;
            sel_idx = 0;
        }

        std::vector<std::string> item_labels;
        item_labels.reserve(aud.items.size());
        std::vector<const char*> item_ptrs;
        item_ptrs.reserve(aud.items.size());
        for (const auto& it : aud.items) {
            char buf[160]{};
            char prefix[12]{};
            {
                char flags[5]{};
                int fpos = 0;
                if (it.is_solo) flags[fpos++] = 'S';
                if (it.is_muted) flags[fpos++] = 'M';
                if (it.is_brought) flags[fpos++] = 'B';
                if (engine.IsEmitterHijacked(it.game_obj)) flags[fpos++] = 'H';
                flags[fpos] = '\0';
                if (fpos > 0) {
                    std::snprintf(prefix, sizeof(prefix), "[%s] ", flags);
                }
            }

            char dist_buf[24]{};
            if (it.has_position && it.dist_to_listener >= 0.0f) {
                std::snprintf(dist_buf, sizeof(dist_buf), "%.1fm",
                              static_cast<double>(it.dist_to_listener));
            } else {
                std::snprintf(dist_buf, sizeof(dist_buf), "n/a");
            }

            if (!it.name.empty()) {
                std::snprintf(buf, sizeof(buf), "%s[%s] 0x%llx | %.40s",
                              prefix,
                              dist_buf, static_cast<unsigned long long>(it.game_obj),
                              it.name.c_str());
            } else if (it.last_event_id != 0u) {
                std::snprintf(buf, sizeof(buf), "%s[%s] 0x%llx | Ev 0x%08x",
                              prefix,
                              dist_buf, static_cast<unsigned long long>(it.game_obj),
                              it.last_event_id);
            } else {
                std::snprintf(buf, sizeof(buf), "%s[%s] 0x%llx",
                              prefix,
                              dist_buf, static_cast<unsigned long long>(it.game_obj));
            }
            item_labels.emplace_back(buf);
        }
        for (const auto& lbl : item_labels) {
            item_ptrs.push_back(lbl.c_str());
        }

        if (ui->combo("Emitter##edmp_aud_list", &sel_idx, item_ptrs.data(),
                      static_cast<int>(item_ptrs.size()))) {
            if (sel_idx >= 0 && static_cast<std::size_t>(sel_idx) < aud.items.size()) {
                auditor_selected_go = aud.items[static_cast<std::size_t>(sel_idx)].game_obj;
            }
        }

        if (ui->button("Prev##edmp_aud_prev")) {
            sel_idx = (sel_idx > 0) ? (sel_idx - 1) : static_cast<int>(aud.items.size() - 1u);
            auditor_selected_go = aud.items[static_cast<std::size_t>(sel_idx)].game_obj;
        }
        ui->sameLine();
        if (ui->button("Next##edmp_aud_next")) {
            sel_idx = (sel_idx + 1) % static_cast<int>(aud.items.size());
            auditor_selected_go = aud.items[static_cast<std::size_t>(sel_idx)].game_obj;
        }

        const auto& cur = aud.items[static_cast<std::size_t>(sel_idx)];
        if (cur.has_position) {
            std::snprintf(line, sizeof(line),
                          "Pos: (%.2f, %.2f, %.2f) | Dist: %.2fm | MultiPos: %s(%u)",
                          static_cast<double>(cur.position.X),
                          static_cast<double>(cur.position.Y),
                          static_cast<double>(cur.position.Z),
                          static_cast<double>(cur.dist_to_listener),
                          cur.is_multi_pos ? "Yes" : "No",
                          static_cast<unsigned>(cur.multi_pos_count));
        } else {
            std::snprintf(line, sizeof(line), "Pos: none | Dist: n/a | MultiPos: No(0)");
        }
        ui->text(line);

        if (cur.ship_frame_yaw_delta_deg >= 0.0f) {
            std::snprintf(line, sizeof(line),
                          "Obs/Occ: %.2f/%.2f | Listeners: %u | ShipFrame dYaw: %.1f deg",
                          static_cast<double>(cur.obstruction),
                          static_cast<double>(cur.occlusion), cur.listener_count,
                          static_cast<double>(cur.ship_frame_yaw_delta_deg));
        } else {
            std::snprintf(line, sizeof(line),
                          "Obs/Occ: %.2f/%.2f | Listeners: %u | ShipFrame dYaw: n/a",
                          static_cast<double>(cur.obstruction),
                          static_cast<double>(cur.occlusion), cur.listener_count);
        }
        ui->text(line);

        {
            int pos = std::snprintf(line, sizeof(line), "Ev: ");
            if (cur.recent_event_count == 0u) {
                pos += std::snprintf(line + pos, sizeof(line) - static_cast<std::size_t>(pos), "none");
            } else {
                for (std::uint32_t e = 0u;
                     e < cur.recent_event_count && pos > 0 &&
                     static_cast<std::size_t>(pos) < sizeof(line);
                     ++e) {
                    const int n = std::snprintf(
                        line + pos, sizeof(line) - static_cast<std::size_t>(pos), "%s0x%08x",
                        (e > 0u) ? "," : "", cur.recent_events[e]);
                    if (n < 0) break;
                    pos += n;
                }
            }
            if (pos > 0 && static_cast<std::size_t>(pos) < sizeof(line)) {
                const int n = std::snprintf(line + pos, sizeof(line) - static_cast<std::size_t>(pos),
                                            " | Aux: ");
                if (n > 0) pos += n;
            }
            if (cur.aux_send_count == 0u && pos > 0 &&
                static_cast<std::size_t>(pos) < sizeof(line)) {
                std::snprintf(line + pos, sizeof(line) - static_cast<std::size_t>(pos), "none");
            } else {
                for (std::uint32_t a = 0u;
                     a < cur.aux_send_count && pos > 0 &&
                     static_cast<std::size_t>(pos) < sizeof(line);
                     ++a) {
                    const int n = std::snprintf(
                        line + pos, sizeof(line) - static_cast<std::size_t>(pos), "%s0x%08x@%.2f",
                        (a > 0u) ? "," : "", cur.aux_sends[a].aux_bus_id,
                        static_cast<double>(cur.aux_sends[a].gain));
                    if (n < 0) break;
                    pos += n;
                }
            }
            ui->textDisabled(line);
        }

        if (ui->button(cur.is_solo ? "UnSolo##edmp_aud_solo" : "Solo##edmp_aud_solo")) {
            engine.AuditorToggleSolo(cur.game_obj);
        }
        ui->sameLine();
        if (ui->button(cur.is_muted ? "UnMute##edmp_aud_mute" : "Mute##edmp_aud_mute")) {
            engine.AuditorToggleMute(cur.game_obj);
        }
        ui->sameLine();
        if (ui->button(cur.is_brought ? "Restore Pos##edmp_aud_bring"
                                      : "Bring Here##edmp_aud_bring")) {
            engine.AuditorBringToListener(cur.game_obj);
        }
        ui->sameLine();
        const bool can_ping = (cur.last_event_id != 0u);
        const bool has_disabled_scope = HasUiDisabledScope(ui);
        if (!can_ping && has_disabled_scope) {
            ui->beginDisabled(true);
        }
        if (ui->button("Ping 5s##edmp_aud_ping") && can_ping) {
            engine.AuditorPing(cur.game_obj, cur.last_event_id);
        }
        if (!can_ping && has_disabled_scope) {
            ui->endDisabled();
        }
        const bool cur_hijacked = engine.IsEmitterHijacked(cur.game_obj);
        if (ui->button(cur_hijacked ? "Release Hijack##edmp_aud_hijack"
                                    : "Hijack with EDMP##edmp_aud_hijack")) {
            engine.AuditorToggleHijack(cur.game_obj, cur.last_event_id);
        }
    } else {
        ui->textDisabled("No game emitters match current filter");
    }

    if (ui->button("Dump Snapshot##edmp_aud_snap")) {
        auditor_last_dump_count = engine.AuditorDumpSnapshot("ui_manual");
        auditor_dump_done = true;
    }
    ui->sameLine();
    if (ui->button("Dump BKHD v135##edmp_aud_bkhd")) {
        engine.AuditorArmBkhd135Dump();
        auditor_bkhd_armed = true;
    }
    ui->sameLine();
    if (ui->button("Reset All##edmp_aud_reset")) {
        engine.AuditorResetAll();
    }

    if (auditor_dump_done || auditor_bkhd_armed) {
        char snap_buf[64]{};
        if (auditor_dump_done) {
            std::snprintf(snap_buf, sizeof(snap_buf), "Snapshot logged (%zu emitters)",
                          auditor_last_dump_count);
        }
        std::snprintf(line, sizeof(line), "%s%s%s", snap_buf,
                      (auditor_dump_done && auditor_bkhd_armed) ? " | " : "",
                      auditor_bkhd_armed ? "BKHD v135 dump armed (next LoadBankMemoryView)" : "");
        ui->textDisabled(line);
    }

}

void RenderProviderStatusAndSelector(const EdpeUiApi* ui, EdmpEngine& engine,
                                     ProviderRegistry& registry, IMediaProvider* active,
                                     const TelemetrySnapshot& snap, bool connected) {
    char line[256]{};
    const std::string_view provider_name =
        active ? active->DisplayName() : std::string_view("None");

    if (snap.active_bus_count > 1u) {
        std::snprintf(line, sizeof(line),
                      "Provider: %.*s (%s) | Engine: %s | Buses: %u active | PlayingID: %u",
                      static_cast<int>(provider_name.size()), provider_name.data(),
                      connected ? "Connected" : "Offline",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      snap.active_bus_count, snap.playing_id);
    } else if (snap.active_bus_count == 0u) {
        std::snprintf(line, sizeof(line),
                      "Provider: %.*s (%s) | Engine: %s | Bus: none | PlayingID: %u",
                      static_cast<int>(provider_name.size()), provider_name.data(),
                      connected ? "Connected" : "Offline",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      snap.playing_id);
    } else {
        std::snprintf(line, sizeof(line),
                      "Provider: %.*s (%s) | Engine: %s | Bus: %s | PlayingID: %u",
                      static_cast<int>(provider_name.size()), provider_name.data(),
                      connected ? "Connected" : "Offline",
                      snap.initialized ? "Ready" : "Waiting for Wwise",
                      RoutingModeToString(snap.routing_mode), snap.playing_id);
    }
    ui->text(line);

    if (registry.ProviderCount() > 1u) {
        const auto providers = registry.ListProviders();
        std::array<const char*, ProviderRegistry::kMaxProviders> labels{};
        int cur_idx = 0;
        int n = 0;
        for (const auto& ps : providers) {
            if (static_cast<std::size_t>(n) >= ProviderRegistry::kMaxProviders) {
                break;
            }
            labels[static_cast<std::size_t>(n)] = ps.display_name.c_str();
            if (ps.is_active) {
                cur_idx = n;
            }
            ++n;
        }
        if (n > 1 && ui->combo("Active Provider##edmp_provider", &cur_idx, labels.data(), n)) {
            if (cur_idx >= 0 && static_cast<std::size_t>(cur_idx) < providers.size()) {
                registry.RequestSwitchProvider(providers[static_cast<std::size_t>(cur_idx)].id);
            }
        }
    }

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
                      "Audio Ring: avail=%u write=%llu read=%llu flags=0x%x srcRate=%u Hz",
                      snap.ring_available_frames,
                      static_cast<unsigned long long>(snap.ring_write_idx),
                      static_cast<unsigned long long>(snap.ring_read_idx), snap.ring_flags,
                      snap.ring_producer_sample_rate);
        ui->text(line);
    } else {
        ui->textDisabled("Audio Ring: inactive");
    }
    (void)engine;
}

void RenderNowPlayingControls(const EdpeUiApi* ui, EdmpEngine& engine, IMediaProvider* active,
                              UiProviderCache& cache, bool show_queue_and_lyrics) {
    char line[256]{};
    const std::uint64_t caps = active ? active->Capabilities() : 0u;

    // Auth prompt banner if unauthenticated or pending auth
    if (active) {
        switch (cache.auth.status) {
            case AuthStatus::Unauthenticated:
            case AuthStatus::Expired:
                if (ui->button("Sign In##edmp_auth_begin")) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_BEGIN_AUTH);
                    cmd.arg_u32_a = EDMP_AUTH_METHOD_AUTO;
                    active->SendCommand(cmd);
                }
                break;
            case AuthStatus::PendingDeviceCode:
                std::snprintf(line, sizeof(line), "Sign in at %s | Code: %s",
                              cache.auth.verification_uri.c_str(), cache.auth.user_code.c_str());
                ui->text(line);
                if (ui->button("Cancel Sign-In##edmp_auth_cancel")) {
                    active->SendCommand(MakeEdmpCommand(EDMP_CMD_CANCEL_AUTH));
                }
                break;
            case AuthStatus::PendingTokenInput:
                ui->text("Enter provider token / cookie header:");
                if (HasUiV3InputText(ui)) {
                    ui->inputText("Token##edmp_auth_token", cache.token_buf,
                                  sizeof(cache.token_buf));
                    ui->sameLine();
                    if (ui->button("Submit##edmp_auth_submit")) {
                        auto cmd = MakeEdmpCommand(EDMP_CMD_SUBMIT_TOKEN);
                        cmd.str_arg_a = cache.token_buf;
                        active->SendCommand(cmd);
                        std::memset(cache.token_buf, 0, sizeof(cache.token_buf));
                    }
                }
                break;
            case AuthStatus::Error:
                std::snprintf(line, sizeof(line), "Auth Error: %s",
                              cache.auth.error_message.c_str());
                ui->textDisabled(line);
                break;
            case AuthStatus::Authenticated:
            case AuthStatus::PendingLoopback:
                break;
        }
    }

    if (!cache.meta.title.empty()) {
        std::snprintf(line, sizeof(line), "Track: %s", cache.meta.title.c_str());
        ui->text(line);
        if (!cache.meta.artist.empty()) {
            std::snprintf(line, sizeof(line), "Artist: %s", cache.meta.artist.c_str());
            ui->text(line);
        }
        const unsigned long long pos_s = cache.pb.position_ms / 1000ULL;
        const unsigned long long dur_s = cache.pb.duration_ms / 1000ULL;
        std::snprintf(line, sizeof(line), "State: %s (%llu:%02llu / %llu:%02llu)",
                      cache.pb.is_playing ? "Playing" : "Paused", pos_s / 60ULL, pos_s % 60ULL,
                      dur_s / 60ULL, dur_s % 60ULL);
        ui->text(line);
    } else {
        ui->textDisabled("No active track metadata");
    }

    if (ui->button("Prev##edmp_prev") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_PREV));
    }
    ui->sameLine();
    if (ui->button(cache.pb.is_playing ? "Pause##edmp_pp" : "Play##edmp_pp") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_PLAY_PAUSE));
    }
    ui->sameLine();
    if (ui->button("Next##edmp_next") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_NEXT));
    }

    if (active && (caps & EDMP_CAP_SUPPORTS_LIKES) != 0u) {
        ui->sameLine();
        const bool is_liked = (cache.pb.like_status == LikeStatus::Liked);
        if (ui->button(is_liked ? "Liked##edmp_like" : "Like##edmp_like")) {
            auto cmd = MakeEdmpCommand(EDMP_CMD_SET_LIKE);
            cmd.arg_u32_a = is_liked ? EDMP_LIKE_NONE : EDMP_LIKE_LIKED;
            active->SendCommand(cmd);
        }
    }

    if (active && (caps & EDMP_CAP_SUPPORTS_SEEK) != 0u && cache.pb.duration_ms > 0u) {
        float pos_sec = static_cast<float>(cache.pb.position_ms) / 1000.0f;
        const float dur_sec = static_cast<float>(cache.pb.duration_ms) / 1000.0f;
        if (ui->sliderFloat("Seek (s)##edmp_seek", &pos_sec, 0.0f, dur_sec, "%.0f s")) {
            auto cmd = MakeEdmpCommand(EDMP_CMD_SEEK_MS);
            cmd.arg_u64 = static_cast<std::uint64_t>(pos_sec * 1000.0f);
            active->SendCommand(cmd);
        }
    }

    float vol = GetGlobalAudioState().volume.load(std::memory_order_relaxed);
    if (ui->sliderFloat("Master Volume##edmp_vol", &vol, 0.0f, 1.0f, "%.2f")) {
        engine.SetVolumeLocal(vol,
                              GetGlobalAudioState().current_time_ms.load(std::memory_order_relaxed));
    }

    if (show_queue_and_lyrics && active) {
        if ((caps & EDMP_CAP_SUPPORTS_QUEUE_EDIT) != 0u && !cache.queue.items.empty()) {
            ui->separator();
            ui->text("Queue:");
            const std::size_t show_n = std::min<std::size_t>(cache.queue.items.size(), 12u);
            for (std::size_t i = 0u; i < show_n; ++i) {
                const auto& qi = cache.queue.items[i];
                std::snprintf(line, sizeof(line), "%s%zu. %s - %s##edmp_q_%zu",
                              qi.is_current ? "> " : "  ", i + 1u, qi.title.c_str(),
                              qi.artist.c_str(), i);
                if (ui->button(line)) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_QUEUE_INDEX);
                    cmd.arg_u32_a = qi.index;
                    active->SendCommand(cmd);
                }
            }
        }
        if ((caps & EDMP_CAP_SUPPORTS_LYRICS) != 0u && !cache.lyrics.lines.empty()) {
            ui->separator();
            std::snprintf(line, sizeof(line), "Lyrics (%s):",
                          cache.lyrics.source_attribution.c_str());
            ui->textDisabled(line);
            const std::size_t show_n = std::min<std::size_t>(cache.lyrics.lines.size(), 8u);
            for (std::size_t i = 0u; i < show_n; ++i) {
                ui->text(cache.lyrics.lines[i].text_utf8.c_str());
            }
        }
    }
}

void RenderSearchTab(const EdpeUiApi* ui, IMediaProvider* active, UiProviderCache& cache) {
    if (!active || !HasUiV3InputText(ui)) {
        return;
    }
    static const char* kFilterLabels[5] = {"All", "Tracks", "Albums", "Artists", "Playlists"};
    ui->inputText("Search##edmp_search_in", cache.search_buf, sizeof(cache.search_buf));
    ui->sameLine();
    if (ui->button("Go##edmp_search_go") && cache.search_buf[0] != '\0') {
        auto cmd = MakeEdmpCommand(EDMP_CMD_SEARCH);
        cmd.arg_u32_a = static_cast<std::uint32_t>(cache.search_filter_idx);
        cmd.request_generation = cache.next_request_gen++;
        cmd.str_arg_a = cache.search_buf;
        active->SendCommand(cmd);
    }
    ui->combo("Filter##edmp_search_flt", &cache.search_filter_idx, kFilterLabels, 5);
    ui->separator();

    char line[256]{};
    const std::size_t show_n = std::min<std::size_t>(cache.search.items.size(), 20u);
    for (std::size_t i = 0u; i < show_n; ++i) {
        const auto& item = cache.search.items[i];
        std::snprintf(line, sizeof(line), "Play: %s - %s##edmp_sr_%zu", item.title.c_str(),
                      item.subtitle.c_str(), i);
        if (ui->button(line)) {
            auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_CATALOG_ITEM);
            cmd.str_arg_a = item.item_id.c_str();
            active->SendCommand(cmd);
        }
    }
}

void RenderLibraryTab(const EdpeUiApi* ui, IMediaProvider* active, UiProviderCache& cache) {
    if (!active) {
        return;
    }
    auto trigger_browse = [&](std::uint32_t section) {
        auto cmd = MakeEdmpCommand(EDMP_CMD_BROWSE);
        cmd.arg_u32_a = section;
        cmd.request_generation = cache.next_request_gen++;
        active->SendCommand(cmd);
    };
    if (ui->button("Home##edmp_br_home")) trigger_browse(EDMP_BROWSE_SECTION_HOME);
    ui->sameLine();
    if (ui->button("Library##edmp_br_lib")) trigger_browse(EDMP_BROWSE_SECTION_LIBRARY);
    ui->sameLine();
    if (ui->button("Playlists##edmp_br_pl")) trigger_browse(EDMP_BROWSE_SECTION_PLAYLISTS);
    ui->sameLine();
    if (ui->button("Liked##edmp_br_liked")) trigger_browse(EDMP_BROWSE_SECTION_LIKED);
    ui->separator();

    char line[256]{};
    const std::size_t show_n = std::min<std::size_t>(cache.browse.items.size(), 20u);
    for (std::size_t i = 0u; i < show_n; ++i) {
        const auto& item = cache.browse.items[i];
        std::snprintf(line, sizeof(line), "%s (%s)##edmp_br_item_%zu", item.title.c_str(),
                      item.subtitle.c_str(), i);
        if (ui->button(line)) {
            auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_CATALOG_ITEM);
            cmd.str_arg_a = item.item_id.c_str();
            active->SendCommand(cmd);
        }
    }
}

void RenderProviderSettingsTab(const EdpeUiApi* ui, IMediaProvider* active,
                               UiProviderCache& cache) {
    if (!active) {
        return;
    }
    for (std::size_t i = 0u; i < cache.settings.size(); ++i) {
        auto& s = cache.settings[i];
        char lbl[128]{};
        std::snprintf(lbl, sizeof(lbl), "%s##edmp_ps_%zu", s.label.c_str(), i);
        if (s.type == SettingType::Bool) {
            bool val = (s.current_value_utf8 == "true" || s.current_value_utf8 == "1");
            if (ui->checkbox(lbl, &val)) {
                s.current_value_utf8 = val ? "true" : "false";
                auto cmd = MakeEdmpCommand(EDMP_CMD_APPLY_SETTING);
                cmd.str_arg_a = s.key.c_str();
                cmd.str_arg_b = s.current_value_utf8.c_str();
                active->SendCommand(cmd);
            }
        } else if (s.type == SettingType::Int || s.type == SettingType::Float) {
            float val = std::strtof(s.current_value_utf8.c_str(), nullptr);
            const char* fmt = (s.type == SettingType::Int) ? "%.0f" : "%.2f";
            if (ui->sliderFloat(lbl, &val, s.min_value, s.max_value, fmt)) {
                char buf[32]{};
                std::snprintf(buf, sizeof(buf), fmt, static_cast<double>(val));
                s.current_value_utf8 = buf;
                auto cmd = MakeEdmpCommand(EDMP_CMD_APPLY_SETTING);
                cmd.str_arg_a = s.key.c_str();
                cmd.str_arg_b = s.current_value_utf8.c_str();
                active->SendCommand(cmd);
            }
        } else if (s.type == SettingType::Enum && !s.enum_labels.empty()) {
            std::vector<const char*> ptrs;
            ptrs.reserve(s.enum_labels.size());
            int cur = 0;
            for (std::size_t k = 0u; k < s.enum_labels.size(); ++k) {
                ptrs.push_back(s.enum_labels[k].c_str());
                if (s.enum_labels[k] == s.current_value_utf8) {
                    cur = static_cast<int>(k);
                }
            }
            if (ui->combo(lbl, &cur, ptrs.data(), static_cast<int>(ptrs.size()))) {
                if (cur >= 0 && static_cast<std::size_t>(cur) < s.enum_labels.size()) {
                    s.current_value_utf8 = s.enum_labels[static_cast<std::size_t>(cur)];
                    auto cmd = MakeEdmpCommand(EDMP_CMD_APPLY_SETTING);
                    cmd.str_arg_a = s.key.c_str();
                    cmd.str_arg_b = s.current_value_utf8.c_str();
                    active->SendCommand(cmd);
                }
            }
        }
    }
}

}  // namespace

void SetImGuiContext(void* imgui_ctx) noexcept {
#ifdef EDMP_HAS_IMGUI
    if (imgui_ctx) {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(imgui_ctx));
    }
#else
    (void)imgui_ctx;
#endif
}

void RenderEdmpUi(const EdpeUiApi* ui, EdmpEngine& engine, ProviderRegistry& registry) {
    if (!ValidateUiApi(ui)) {
        return;
    }

    engine.NotifyOverlayVisible(WwiseRecon::NowMonotonicMs());

    IMediaProvider* active = registry.ActiveProvider();
    thread_local UiProviderCache cache{};
    cache.ResetForProvider(active);

    if (active) {
        (void)active->CopyPlaybackState(cache.pb, cache.pb_gen);
        (void)active->CopyMetadata(cache.meta, cache.meta_gen);
        (void)active->CopyAuthState(cache.auth, cache.auth_gen);
        (void)active->CopyQueue(cache.queue, cache.queue_gen);
        (void)active->CopySearchResults(cache.search, cache.search_gen);
        (void)active->CopyBrowseResults(cache.browse, cache.browse_gen);
        (void)active->CopyLyrics(cache.lyrics, cache.lyrics_gen);
        (void)active->CopySettingsSchema(cache.settings, cache.settings_gen);
    }

    const bool connected = active ? active->IsConnected() : false;
    const TelemetrySnapshot snap = engine.GetTelemetrySnapshot(connected);

    RenderProviderStatusAndSelector(ui, engine, registry, active, snap, connected);
    ui->separator();

    if (HasUiV3Tabs(ui) && ui->beginTabBar("##edmp_main_tabs")) {
        const std::uint64_t caps = active ? active->Capabilities() : 0u;
        if (ui->beginTabItem("Now Playing##edmp_tab_np")) {
            RenderNowPlayingControls(ui, engine, active, cache, /*show_queue_and_lyrics=*/true);
            ui->endTabItem();
        }
        if (active && (caps & EDMP_CAP_SUPPORTS_SEARCH) != 0u && HasUiV3InputText(ui)) {
            if (ui->beginTabItem("Search##edmp_tab_search")) {
                RenderSearchTab(ui, active, cache);
                ui->endTabItem();
            }
        }
        if (active && (caps & EDMP_CAP_SUPPORTS_LIBRARY) != 0u) {
            if (ui->beginTabItem("Library##edmp_tab_lib")) {
                RenderLibraryTab(ui, active, cache);
                ui->endTabItem();
            }
        }
        if (ui->beginTabItem("Audio & Spatial##edmp_tab_audio")) {
            RenderAudioAndSpatialSection(ui, engine, snap);
            ui->endTabItem();
        }
        if (active && !cache.settings.empty()) {
            if (ui->beginTabItem("Provider Settings##edmp_tab_cfg")) {
                RenderProviderSettingsTab(ui, active, cache);
                ui->endTabItem();
            }
        }
        ui->endTabBar();
    } else {
        // Fail-open EdpeUiApi v1/v2 flat layout
        RenderNowPlayingControls(ui, engine, active, cache, /*show_queue_and_lyrics=*/false);
        RenderAudioAndSpatialSection(ui, engine, snap);
    }
}

void RenderEdmpImGuiTab(EdmpEngine& engine, ProviderRegistry& registry) {
#ifdef EDMP_HAS_IMGUI
    static const EdpeUiApi kDirectImGuiApi{
        EDPE_UI_API_VERSION_V3,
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
        [](const char* label, char* buf, std::size_t bufSize) {
            return (label && buf && bufSize > 0u) ? ImGui::InputText(label, buf, bufSize) : false;
        },
        [](const char* id) { return id ? ImGui::BeginTabBar(id) : false; },
        []() { ImGui::EndTabBar(); },
        [](const char* label) { return label ? ImGui::BeginTabItem(label) : false; },
        []() { ImGui::EndTabItem(); },
        [](const char* id, float w, float h, bool border) {
            return id ? ImGui::BeginChild(id, ImVec2(w, h), border) : false;
        },
        []() { ImGui::EndChild(); },
        nullptr,
        nullptr,
        nullptr,
    };
    RenderEdmpUi(&kDirectImGuiApi, engine, registry);
#else
    (void)engine;
    (void)registry;
#endif
}

}  // namespace edmp
