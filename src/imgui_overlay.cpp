#include "imgui_overlay.h"
#include "wwise_recon.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace edmp {
namespace {

#ifdef EDMP_HAS_IMGUI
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

void RenderAudioAndSpatialSection(EdmpEngine& engine, const TelemetrySnapshot& snap) {
    char line[256]{};
    bool tone = snap.debug_tone_enabled;
    if (ImGui::Checkbox("440 Hz Debug Tone##edmp_tone", &tone)) {
        engine.SetDebugTestTone(tone);
    }
    ImGui::SameLine();
    if (ImGui::Button("Restart Voice / Re-bind Listener##edmp_restart")) {
        engine.RebindAndRestartVoice(WwiseRecon::CapturedListenerId());
    }

    ImGui::Separator();
    bool auto_ctx = snap.auto_context_transitions;
    if (ImGui::Checkbox("Auto Context Transitions (Menu / Cockpit / Suit / Station)##edmp_auto_ctx",
                        &auto_ctx)) {
        engine.SetAutoContextTransitions(auto_ctx);
    }
    ImGui::TextDisabled("Player Context: %s%s", PlayerContextToString(snap.player_context),
                        snap.game_music_muted ? " [In-Game Music Muted]" : "");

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
            ImGui::TextDisabled("%s (standby)", kBusLabels[i]);
        } else {
            ImGui::TextUnformatted(kBusLabels[i]);
        }

        bool bus_en = snap.bus_enabled[i];
        char cb_label[48]{};
        std::snprintf(cb_label, sizeof(cb_label), "Enable##edmp_bus_en_%zu", i);
        if (ImGui::Checkbox(cb_label, &bus_en)) {
            engine.SetBusEnabled(mode, bus_en);
        }
        ImGui::SameLine();
        float bus_vol = snap.bus_volume[i];
        char sl_label[48]{};
        std::snprintf(sl_label, sizeof(sl_label), "Volume##edmp_bus_vol_%zu", i);
        if (ImGui::SliderFloat(sl_label, &bus_vol, 0.0f, 1.0f, "%.2f")) {
            engine.SetBusVolume(mode, bus_vol);
        }

        float bus_rev = snap.bus_reverb[i];
        char rev_label[56]{};
        std::snprintf(rev_label, sizeof(rev_label), "Reverberation##edmp_bus_rev_%zu", i);
        if (ImGui::SliderFloat(rev_label, &bus_rev, 0.0f, 1.0f, "%.2f")) {
            engine.SetBusReverb(mode, bus_rev);
        }
    }

    ImGui::Separator();
    bool auto_env = snap.auto_env_reverb_enabled;
    if (ImGui::Checkbox("Auto Game Reverb (AuxBus)##edmp_auto_env", &auto_env)) {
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
        ImGui::Text("Env Reverb: Manual Override (0x%08x @ %.2f)", snap.aux_bus_id,
                    static_cast<double>(snap.aux_send_gain));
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
            if (n < 0) break;
            pos += n;
        }
        if (pos > 0 && static_cast<std::size_t>(pos) < sizeof(line)) {
            std::snprintf(line + pos, sizeof(line) - static_cast<std::size_t>(pos), ", sum=%.2f)",
                          static_cast<double>(snap.auto_env_active_gain));
        }
        ImGui::TextUnformatted(line);
    } else if (snap.auto_env_active_bus_id != 0u && has_spatial_bus) {
        ImGui::Text("Env Reverb: Active AuxBus 0x%08x (gain=%.2f)", snap.auto_env_active_bus_id,
                    static_cast<double>(snap.auto_env_active_gain));
    } else {
        ImGui::TextDisabled("Env Reverb: Idle / Dry (Music)");
    }

    bool vac_enabled = snap.vacuum_filter_enabled;
    bool duck_enabled = snap.covas_ducking_enabled;
    float duck_gain = snap.covas_ducking_gain;
    bool dyn_changed = false;
    if (ImGui::Checkbox("Canopy Vacuum LPF##edmp_vac", &vac_enabled)) dyn_changed = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("COVAS Voice Ducking##edmp_duck", &duck_enabled)) dyn_changed = true;
    if (ImGui::SliderFloat("Ducking Gain##edmp_duck_gain", &duck_gain, 0.15f, 1.00f, "%.2f")) {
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
    if (spatial_mode_idx < 0 || spatial_mode_idx > 4) spatial_mode_idx = 0;
    if (ImGui::Combo("Cockpit Spatial##edmp_cockpit_spatial", &spatial_mode_idx,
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
    if (ship_class_idx < 0 || ship_class_idx > 3) ship_class_idx = 0;
    if (ImGui::Combo("Cockpit Size##edmp_ship_class", &ship_class_idx, kShipClassLabels, 4)) {
        engine.SetCockpitShipClass(static_cast<ShipClassSetting>(ship_class_idx));
    }

    bool hijack_en = snap.hijack_enabled;
    if (ImGui::Checkbox("Auto-Hijack In-Game Players##edmp_hijack_en", &hijack_en)) {
        engine.SetHijackEnabled(hijack_en);
    }
}

void RenderNowPlayingControls(EdmpEngine& engine, IMediaProvider* active, UiProviderCache& cache) {
    const std::uint64_t caps = active ? active->Capabilities() : 0u;
    if (active) {
        switch (cache.auth.status) {
            case AuthStatus::Unauthenticated:
            case AuthStatus::Expired:
                if (ImGui::Button("Sign In##edmp_auth_begin")) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_BEGIN_AUTH);
                    cmd.arg_u32_a = EDMP_AUTH_METHOD_AUTO;
                    active->SendCommand(cmd);
                }
                break;
            case AuthStatus::PendingDeviceCode:
                ImGui::Text("Sign in at %s | Code: %s", cache.auth.verification_uri.c_str(),
                            cache.auth.user_code.c_str());
                if (ImGui::Button("Cancel Sign-In##edmp_auth_cancel")) {
                    active->SendCommand(MakeEdmpCommand(EDMP_CMD_CANCEL_AUTH));
                }
                break;
            case AuthStatus::PendingTokenInput:
                ImGui::TextUnformatted("Enter provider token / cookie header:");
                ImGui::InputText("Token##edmp_auth_token", cache.token_buf, sizeof(cache.token_buf),
                                 ImGuiInputTextFlags_Password);
                ImGui::SameLine();
                if (ImGui::Button("Submit##edmp_auth_submit")) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_SUBMIT_TOKEN);
                    cmd.str_arg_a = cache.token_buf;
                    active->SendCommand(cmd);
                    std::memset(cache.token_buf, 0, sizeof(cache.token_buf));
                }
                break;
            case AuthStatus::Error:
                ImGui::TextDisabled("Auth Error: %s", cache.auth.error_message.c_str());
                break;
            case AuthStatus::Authenticated:
            case AuthStatus::PendingLoopback:
                break;
        }
    }

    if (!cache.meta.title.empty()) {
        ImGui::Text("Track: %s", cache.meta.title.c_str());
        if (!cache.meta.artist.empty()) {
            ImGui::Text("Artist: %s", cache.meta.artist.c_str());
        }
    } else {
        ImGui::TextDisabled("No active track metadata");
    }

    if (ImGui::Button("Prev##edmp_prev") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_PREV));
    }
    ImGui::SameLine();
    if (ImGui::Button(cache.pb.is_playing ? "Pause##edmp_pp" : "Play##edmp_pp") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_PLAY_PAUSE));
    }
    ImGui::SameLine();
    if (ImGui::Button("Next##edmp_next") && active) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_NEXT));
    }
    if (active && (caps & EDMP_CAP_SUPPORTS_LIKES) != 0u) {
        ImGui::SameLine();
        const bool is_liked = (cache.pb.like_status == LikeStatus::Liked);
        if (ImGui::Button(is_liked ? "Liked##edmp_like" : "Like##edmp_like")) {
            auto cmd = MakeEdmpCommand(EDMP_CMD_SET_LIKE);
            cmd.arg_u32_a = is_liked ? EDMP_LIKE_NONE : EDMP_LIKE_LIKED;
            active->SendCommand(cmd);
        }
    }

    float vol = GetGlobalAudioState().volume.load(std::memory_order_relaxed);
    if (ImGui::SliderFloat("Master Volume##edmp_vol", &vol, 0.0f, 1.0f, "%.2f")) {
        engine.SetVolumeLocal(vol,
                              GetGlobalAudioState().current_time_ms.load(std::memory_order_relaxed));
    }
}
#endif

}  // namespace

void RenderEdmpOverlay(EdmpEngine& engine, ProviderRegistry& registry, OverlayRenderContext* ctx) {
#ifdef EDMP_HAS_IMGUI
    if (ImGui::GetCurrentContext() == nullptr) {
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

    ImGui::SetNextWindowSize(ImVec2(960.0f, 620.0f), ImGuiCond_FirstUseEver);
    bool* p_open = ctx ? ctx->overlay_open : nullptr;
    if (ImGui::Begin("EDMP - YouTube Music", p_open)) {
        if (ImGui::BeginTabBar("##edmp_main_tabs")) {
            if (ImGui::BeginTabItem("Now Playing##edmp_tab_np")) {
                RenderNowPlayingControls(engine, active, cache);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Audio & Spatial##edmp_tab_audio")) {
                RenderAudioAndSpatialSection(engine, snap);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
#else
    (void)engine;
    (void)registry;
    (void)ctx;
#endif
}

}  // namespace edmp
