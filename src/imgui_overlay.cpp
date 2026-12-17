#include "imgui_overlay.h"
#include "ui_theme.h"
#include "wwise_recon.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace edmp {

int FindActiveLyricIndex(const LyricsSnapshot& lyrics, std::uint64_t position_ms) noexcept {
    if (!lyrics.is_synced || lyrics.lines.empty()) {
        return -1;
    }
    if (position_ms < lyrics.lines.front().time_ms) {
        return -1;
    }
    int active = -1;
    for (std::size_t i = 0u; i < lyrics.lines.size(); ++i) {
        if (lyrics.lines[i].time_ms <= position_ms) {
            active = static_cast<int>(i);
        } else {
            break;
        }
    }
    return active;
}

void FormatDurationMs(std::uint64_t ms, char* buf, std::size_t buf_size) noexcept {
    if (!buf || buf_size == 0u) {
        return;
    }
    const std::uint64_t total_sec = ms / 1000u;
    const std::uint64_t hours = total_sec / 3600u;
    const unsigned minutes = static_cast<unsigned>((total_sec % 3600u) / 60u);
    const unsigned seconds = static_cast<unsigned>(total_sec % 60u);
    if (hours > 0u) {
        std::snprintf(buf, buf_size, "%llu:%02u:%02u",
                      static_cast<unsigned long long>(hours),
                      minutes,
                      seconds);
    } else {
        std::snprintf(buf, buf_size, "%u:%02u",
                      minutes,
                      seconds);
    }
}

float SeekSliderState::DisplayValueSec(std::uint64_t incoming_pos_ms,
                                       std::uint64_t duration_ms) const noexcept {
    const float dur_sec = static_cast<float>(duration_ms) / 1000.0f;
    if (dur_sec <= 0.0f) {
        return 0.0f;
    }
    if (is_dragging) {
        return std::clamp(drag_pos_sec, 0.0f, dur_sec);
    }
    const float pos_sec = static_cast<float>(incoming_pos_ms) / 1000.0f;
    return std::clamp(pos_sec, 0.0f, dur_sec);
}

std::optional<std::uint64_t> SeekSliderState::UpdateInteraction(
    float slider_value_sec, bool slider_changed, bool is_item_active,
    bool is_item_deactivated_after_edit, std::uint64_t duration_ms) noexcept {
    if (duration_ms == 0u) {
        Reset();
        return std::nullopt;
    }
    const float dur_sec = static_cast<float>(duration_ms) / 1000.0f;
    const float clamped =
        std::isfinite(slider_value_sec) ? std::clamp(slider_value_sec, 0.0f, dur_sec) : 0.0f;

    if (is_item_active) {
        is_dragging = true;
        drag_pos_sec = clamped;
        return std::nullopt;
    }

    if (is_item_deactivated_after_edit) {
        is_dragging = false;
        drag_pos_sec = clamped;
        const auto target_ms = static_cast<std::uint64_t>(std::llround(clamped * 1000.0f));
        return std::min(target_ms, duration_ms);
    }

    if (slider_changed) {
        is_dragging = false;
        drag_pos_sec = clamped;
        const auto target_ms = static_cast<std::uint64_t>(std::llround(clamped * 1000.0f));
        return std::min(target_ms, duration_ms);
    }

    is_dragging = false;
    return std::nullopt;
}

#ifdef EDMP_HAS_IMGUI
namespace {

enum class NavPage : int {
    NowPlaying = 0,
    Search = 1,
    Library = 2,
    Queue = 3,
    AudioSpatial = 4,
    Settings = 5,
};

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

    NavPage active_page = NavPage::NowPlaying;
    int now_playing_right_tab = 0;  // 0 = Lyrics, 1 = Up Next
    int last_scrolled_lyric_idx = -2;
    std::uint64_t last_track_meta_gen = 0u;
    SeekSliderState seek_slider{};

    char search_buf[256]{};
    char token_buf[512]{};
    int search_filter_idx = 0;
    int library_section_idx = 0;
    std::uint64_t next_request_gen = 1u;

    bool theme_applied = false;
    UiTheme applied_theme = UiTheme::YtmDark;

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
        seek_slider.Reset();
        last_scrolled_lyric_idx = -2;
        last_track_meta_gen = 0u;
    }
};

void DrawArtworkBox(void* tex_id, float size, const ThemePalette& pal) {
    if (tex_id != nullptr) {
        ImGui::Image(reinterpret_cast<ImTextureID>(tex_id), ImVec2(size, size));
        return;
    }
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 end(pos.x + size, pos.y + size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, end, ImGui::ColorConvertFloat4ToU32(pal.bg_hover), 6.0f);
    dl->AddRect(pos, end, ImGui::ColorConvertFloat4ToU32(pal.border), 6.0f);
    const char* glyph = size >= 100.0f ? "EDMP" : "M";
    const ImVec2 text_sz = ImGui::CalcTextSize(glyph);
    dl->AddText(ImVec2(pos.x + (size - text_sz.x) * 0.5f, pos.y + (size - text_sz.y) * 0.5f),
                ImGui::ColorConvertFloat4ToU32(pal.text_muted), glyph);
    ImGui::Dummy(ImVec2(size, size));
}

bool AccentButton(const char* label, bool is_accent, const ThemePalette& pal,
                  const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    if (is_accent) {
        ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accent_hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accent_active);
    }
    const bool clicked = ImGui::Button(label, size);
    if (is_accent) {
        ImGui::PopStyleColor(3);
    }
    return clicked;
}

void RenderAuthBannerIfNeeded(IMediaProvider* active, UiProviderCache& cache,
                              const ThemePalette& pal) {
    if (!active) {
        return;
    }
    switch (cache.auth.status) {
        case AuthStatus::PendingDeviceCode:
            ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.bg_hover);
            if (ImGui::BeginChild("##edmp_auth_banner", ImVec2(0.0f, 64.0f),
                                  ImGuiChildFlags_Borders)) {
                ImGui::Text("Sign in at: %s   |   Code: %s", cache.auth.verification_uri.c_str(),
                            cache.auth.user_code.c_str());
                if (ImGui::Button("Cancel Sign-In##edmp_auth_cancel")) {
                    active->SendCommand(MakeEdmpCommand(EDMP_CMD_CANCEL_AUTH));
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Spacing();
            break;
        case AuthStatus::PendingTokenInput:
            ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.bg_hover);
            if (ImGui::BeginChild("##edmp_token_banner", ImVec2(0.0f, 70.0f),
                                  ImGuiChildFlags_Borders)) {
                ImGui::TextUnformatted("Paste provider token / cookie header:");
                ImGui::SetNextItemWidth(-90.0f);
                const bool enter = ImGui::InputText(
                    "##edmp_auth_token", cache.token_buf, sizeof(cache.token_buf),
                    ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if ((AccentButton("Submit##edmp_auth_submit", true, pal) || enter) &&
                    cache.token_buf[0] != '\0') {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_SUBMIT_TOKEN);
                    cmd.str_arg_a = cache.token_buf;
                    active->SendCommand(cmd);
                    std::memset(cache.token_buf, 0, sizeof(cache.token_buf));
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Spacing();
            break;
        case AuthStatus::Error:
            ImGui::TextColored(pal.status_warn, "Auth Error: %s",
                               cache.auth.error_message.c_str());
            ImGui::Spacing();
            break;
        default:
            break;
    }
}

void RenderSidebar(ProviderRegistry& registry, IMediaProvider* active, UiProviderCache& cache,
                   const ThemePalette& pal, bool connected, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.bg_panel);
    if (ImGui::BeginChild("##edmp_sidebar", ImVec2(186.0f, height), ImGuiChildFlags_Borders)) {
        // Brand & provider status
        ImGui::TextColored(pal.accent, "EDMP");
        ImGui::SameLine();
        ImGui::TextDisabled("v%s", EDMP_VERSION);

        const std::string_view pname =
            active ? active->DisplayName() : std::string_view("No Provider");
        ImGui::TextColored(connected ? pal.status_ok : pal.text_muted,
                           connected ? "[ON]" : "[OFF]");
        ImGui::SameLine();
        ImGui::Text("%.*s", static_cast<int>(pname.size()), pname.data());

        if (registry.ProviderCount() > 1u) {
            const auto providers = registry.ListProviders();
            std::array<const char*, ProviderRegistry::kMaxProviders> labels{};
            int cur_idx = 0;
            int n = 0;
            for (const auto& ps : providers) {
                if (static_cast<std::size_t>(n) >= ProviderRegistry::kMaxProviders) break;
                labels[static_cast<std::size_t>(n)] = ps.display_name.c_str();
                if (ps.is_active) cur_idx = n;
                ++n;
            }
            ImGui::SetNextItemWidth(-1.0f);
            if (n > 1 && ImGui::Combo("##edmp_provider_sel", &cur_idx, labels.data(), n)) {
                if (cur_idx >= 0 && static_cast<std::size_t>(cur_idx) < providers.size()) {
                    registry.RequestSwitchProvider(providers[static_cast<std::size_t>(cur_idx)].id);
                }
            }
        }

        ImGui::Separator();
        ImGui::Spacing();

        const std::uint64_t caps = active ? active->Capabilities() : 0u;
        const bool can_search = (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_SEARCH) != 0u);
        const bool can_library = (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_LIBRARY) != 0u);
        const bool can_queue = (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_QUEUE_EDIT) != 0u);

        // Guard active page if provider switched to a less-capable one
        if ((cache.active_page == NavPage::Search && !can_search) ||
            (cache.active_page == NavPage::Library && !can_library) ||
            (cache.active_page == NavPage::Queue && !can_queue)) {
            cache.active_page = NavPage::NowPlaying;
        }

        auto nav_button = [&](const char* label, NavPage page) {
            const bool selected = (cache.active_page == page);
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.05f, 0.5f));
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.28f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                      ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.38f));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.bg_hover);
            }
            if (ImGui::Button(label, ImVec2(-1.0f, 32.0f))) {
                cache.active_page = page;
            }
            ImGui::PopStyleColor(2);
            ImGui::PopStyleVar();
        };

        nav_button("Now Playing##nav_np", NavPage::NowPlaying);
        if (can_search) nav_button("Search##nav_search", NavPage::Search);
        if (can_library) nav_button("Library##nav_lib", NavPage::Library);
        if (can_queue) nav_button("Queue##nav_q", NavPage::Queue);
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        nav_button("Audio & Spatial##nav_audio", NavPage::AudioSpatial);
        nav_button("Settings##nav_settings", NavPage::Settings);

        // Bottom account section
        const float footer_h = 54.0f;
        const float avail_y = ImGui::GetContentRegionAvail().y;
        if (avail_y > footer_h) {
            ImGui::Dummy(ImVec2(0.0f, avail_y - footer_h));
        }
        ImGui::Separator();
        if (!active) {
            ImGui::TextDisabled("No active provider");
        } else if (cache.auth.status == AuthStatus::Authenticated) {
            const char* acct = cache.auth.account_label.empty() ? "Signed In"
                                                                : cache.auth.account_label.c_str();
            ImGui::TextColored(pal.status_ok, "Account");
            ImGui::TextDisabled("%s", acct);
        } else if (cache.auth.status == AuthStatus::PendingDeviceCode ||
                   cache.auth.status == AuthStatus::PendingLoopback ||
                   cache.auth.status == AuthStatus::PendingTokenInput) {
            ImGui::TextColored(pal.status_warn, "Signing in...");
        } else {
            if (AccentButton("Sign In##side_signin", true, pal, ImVec2(-1.0f, 28.0f))) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_BEGIN_AUTH);
                cmd.arg_u32_a = EDMP_AUTH_METHOD_AUTO;
                active->SendCommand(cmd);
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void RenderNowPlayingPage(IMediaProvider* active, UiProviderCache& cache,
                          const OverlayRenderContext* ctx, const ThemePalette& pal) {
    RenderAuthBannerIfNeeded(active, cache, pal);

    if (cache.meta.generation != cache.last_track_meta_gen) {
        cache.last_track_meta_gen = cache.meta.generation;
        cache.last_scrolled_lyric_idx = -2;
    }

    if (ImGui::BeginTable("##edmp_np_cols", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Art", ImGuiTableColumnFlags_WidthFixed, 224.0f);
        ImGui::TableSetupColumn("Right", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow();

        // Left column: big square artwork + track metadata
        ImGui::TableSetColumnIndex(0);
        void* tex = ctx ? ctx->artwork_texture_id : nullptr;
        DrawArtworkBox(tex, 196.0f, pal);
        ImGui::Spacing();
        if (!cache.meta.title.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 210.0f);
            ImGui::TextUnformatted(cache.meta.title.c_str());
            if (!cache.meta.artist.empty()) {
                ImGui::TextColored(pal.text_muted, "%s", cache.meta.artist.c_str());
            }
            if (!cache.meta.album.empty()) {
                ImGui::TextDisabled("%s", cache.meta.album.c_str());
            }
            ImGui::PopTextWrapPos();
        } else {
            ImGui::TextDisabled("Nothing playing");
            ImGui::TextDisabled("Use Search or Library to start.");
        }

        // Right column: Lyrics / Up Next segmented toggle + scrollable content
        ImGui::TableSetColumnIndex(1);
        if (AccentButton("Lyrics##np_tab_lyr", cache.now_playing_right_tab == 0, pal)) {
            cache.now_playing_right_tab = 0;
        }
        ImGui::SameLine();
        if (AccentButton("Up Next##np_tab_q", cache.now_playing_right_tab == 1, pal)) {
            cache.now_playing_right_tab = 1;
        }
        if (cache.now_playing_right_tab == 0 && !cache.lyrics.source_attribution.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%s%s)", cache.lyrics.source_attribution.c_str(),
                                cache.lyrics.is_synced ? " · Synced" : "");
        }
        ImGui::Separator();

        if (ImGui::BeginChild("##edmp_np_right_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
            if (cache.now_playing_right_tab == 0) {
                if (cache.lyrics.lines.empty()) {
                    ImGui::Spacing();
                    ImGui::TextDisabled("No lyrics available for this track.");
                } else {
                    const int active_idx = FindActiveLyricIndex(cache.lyrics, cache.pb.position_ms);
                    const bool should_scroll =
                        cache.lyrics.is_synced && active_idx >= 0 &&
                        active_idx != cache.last_scrolled_lyric_idx;
                    if (should_scroll) {
                        cache.last_scrolled_lyric_idx = active_idx;
                    }

                    const std::uint64_t caps = active ? active->Capabilities() : 0u;
                    const bool can_seek =
                        (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_SEEK) != 0u);

                    for (std::size_t i = 0u; i < cache.lyrics.lines.size(); ++i) {
                        const auto& ln = cache.lyrics.lines[i];
                        const bool is_cur = (static_cast<int>(i) == active_idx);
                        const char* text = ln.text_utf8.empty() ? " " : ln.text_utf8.c_str();

                        if (is_cur && should_scroll) {
                            ImGui::SetScrollHereY(0.45f);
                        }

                        ImGui::PushID(static_cast<int>(i));
                        if (is_cur) {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.text_primary);
                            ImGui::PushStyleColor(
                                ImGuiCol_Header,
                                ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.20f));
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.text_muted);
                        }

                        const bool clicked = ImGui::Selectable(
                            text, is_cur, ImGuiSelectableFlags_AllowDoubleClick);

                        ImGui::PopStyleColor(is_cur ? 2 : 1);
                        ImGui::PopID();

                        if (clicked && cache.lyrics.is_synced && can_seek) {
                            auto cmd = MakeEdmpCommand(EDMP_CMD_SEEK_MS);
                            cmd.arg_u64 = ln.time_ms;
                            active->SendCommand(cmd);
                        }
                    }
                }
            } else {
                if (cache.queue.items.empty()) {
                    ImGui::Spacing();
                    ImGui::TextDisabled("Queue is empty.");
                } else {
                    char dur_buf[32]{};
                    for (std::size_t i = 0u; i < cache.queue.items.size(); ++i) {
                        const auto& qi = cache.queue.items[i];
                        FormatDurationMs(qi.duration_ms, dur_buf, sizeof(dur_buf));
                        ImGui::PushID(static_cast<int>(i));
                        if (qi.is_current) {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.accent);
                        }
                        char row_lbl[320]{};
                        std::snprintf(row_lbl, sizeof(row_lbl), "%zu. %s - %s  [%s]", i + 1u,
                                      qi.title.c_str(), qi.artist.c_str(), dur_buf);
                        if (ImGui::Selectable(row_lbl, qi.is_current) && active) {
                            auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_QUEUE_INDEX);
                            cmd.arg_u32_a = qi.index;
                            active->SendCommand(cmd);
                        }
                        if (qi.is_current) {
                            ImGui::PopStyleColor();
                        }
                        ImGui::PopID();
                    }
                }
            }
        }
        ImGui::EndChild();
        ImGui::EndTable();
    }
}

void RenderCatalogTable(const char* table_id, IMediaProvider* active,
                        const std::vector<CatalogItemEntry>& items, const ThemePalette& pal) {
    if (items.empty()) {
        ImGui::Spacing();
        ImGui::TextDisabled("No items to display.");
        return;
    }

    const std::uint64_t caps = active ? active->Capabilities() : 0u;
    const bool can_enqueue = (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_QUEUE_EDIT) != 0u);

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                       ImGuiTableFlags_SizingStretchProp |
                                       ImGuiTableFlags_BordersInnerH;
    if (ImGui::BeginTable(table_id, 4, kFlags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 30.0f);
        ImGui::TableSetupColumn("Title / Artist", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed,
                                can_enqueue ? 96.0f : 58.0f);
        ImGui::TableHeadersRow();

        char dur_buf[32]{};
        for (std::size_t i = 0u; i < items.size(); ++i) {
            const auto& item = items[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            ImGui::TableSetColumnIndex(0);
            ImGui::TextDisabled("%zu", i + 1u);

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(item.title.c_str());
            if (!item.subtitle.empty()) {
                ImGui::TextColored(pal.text_muted, "%s", item.subtitle.c_str());
            }

            ImGui::TableSetColumnIndex(2);
            if (item.duration_ms > 0u) {
                FormatDurationMs(item.duration_ms, dur_buf, sizeof(dur_buf));
                ImGui::TextDisabled("%s", dur_buf);
            } else {
                ImGui::TextDisabled("--:--");
            }

            ImGui::TableSetColumnIndex(3);
            if (AccentButton("Play##cat_play", true, pal) && active) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_CATALOG_ITEM);
                cmd.str_arg_a = item.item_id.c_str();
                cmd.arg_u32_a = static_cast<std::uint32_t>(item.kind);
                active->SendCommand(cmd);
            }
            if (can_enqueue) {
                ImGui::SameLine();
                if (ImGui::Button("+##cat_enq")) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_ENQUEUE_TRACK);
                    cmd.str_arg_a = item.item_id.c_str();
                    cmd.arg_u32_a = 0u;
                    active->SendCommand(cmd);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Add to queue");
                }
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void RenderSearchPage(IMediaProvider* active, UiProviderCache& cache, const ThemePalette& pal) {
    if (!active) {
        ImGui::TextDisabled("No active provider.");
        return;
    }

    auto dispatch_search = [&]() {
        if (cache.search_buf[0] == '\0') return;
        auto cmd = MakeEdmpCommand(EDMP_CMD_SEARCH);
        cmd.arg_u32_a = static_cast<std::uint32_t>(cache.search_filter_idx);
        cmd.request_generation = cache.next_request_gen++;
        cmd.str_arg_a = cache.search_buf;
        active->SendCommand(cmd);
    };

    ImGui::SetNextItemWidth(-90.0f);
    const bool enter = ImGui::InputTextWithHint(
        "##edmp_search_in", "Search songs, albums, artists, playlists...", cache.search_buf,
        sizeof(cache.search_buf), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (AccentButton("Search##edmp_search_go", true, pal, ImVec2(80.0f, 0.0f)) || enter) {
        dispatch_search();
    }

    static constexpr const char* kFilters[5] = {"All", "Tracks", "Albums", "Artists", "Playlists"};
    for (int i = 0; i < 5; ++i) {
        if (i > 0) ImGui::SameLine();
        char chip_lbl[32]{};
        std::snprintf(chip_lbl, sizeof(chip_lbl), "%s##flt_%d", kFilters[i], i);
        if (AccentButton(chip_lbl, cache.search_filter_idx == i, pal)) {
            cache.search_filter_idx = i;
            if (cache.search_buf[0] != '\0') {
                dispatch_search();
            }
        }
    }
    ImGui::Separator();

    RenderCatalogTable("##edmp_search_tbl", active, cache.search.items, pal);
}

void RenderLibraryPage(IMediaProvider* active, UiProviderCache& cache, const ThemePalette& pal) {
    if (!active) {
        ImGui::TextDisabled("No active provider.");
        return;
    }
    static constexpr const char* kSections[4] = {"Home", "Library", "Playlists", "Liked"};
    static constexpr std::uint32_t kSectionIds[4] = {
        EDMP_BROWSE_SECTION_HOME,
        EDMP_BROWSE_SECTION_LIBRARY,
        EDMP_BROWSE_SECTION_PLAYLISTS,
        EDMP_BROWSE_SECTION_LIKED,
    };

    for (int i = 0; i < 4; ++i) {
        if (i > 0) ImGui::SameLine();
        char lbl[32]{};
        std::snprintf(lbl, sizeof(lbl), "%s##lib_sec_%d", kSections[i], i);
        if (AccentButton(lbl, cache.library_section_idx == i, pal)) {
            cache.library_section_idx = i;
            auto cmd = MakeEdmpCommand(EDMP_CMD_BROWSE);
            cmd.arg_u32_a = kSectionIds[i];
            cmd.request_generation = cache.next_request_gen++;
            active->SendCommand(cmd);
        }
    }
    ImGui::Separator();

    RenderCatalogTable("##edmp_library_tbl", active, cache.browse.items, pal);
}

void RenderQueuePage(IMediaProvider* active, UiProviderCache& cache, const ThemePalette& pal) {
    if (!active) {
        ImGui::TextDisabled("No active provider.");
        return;
    }

    ImGui::Text("Queue (%zu tracks)", cache.queue.items.size());
    ImGui::SameLine();
    if (!cache.queue.items.empty() && ImGui::Button("Clear Queue##edmp_q_clear")) {
        active->SendCommand(MakeEdmpCommand(EDMP_CMD_CLEAR_QUEUE));
    }
    ImGui::Separator();

    if (cache.queue.items.empty()) {
        ImGui::Spacing();
        ImGui::TextDisabled("Queue is empty.");
        return;
    }

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                       ImGuiTableFlags_SizingStretchProp |
                                       ImGuiTableFlags_BordersInnerH;
    if (ImGui::BeginTable("##edmp_queue_tbl", 4, kFlags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 34.0f);
        ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 76.0f);
        ImGui::TableHeadersRow();

        char dur_buf[32]{};
        for (std::size_t i = 0u; i < cache.queue.items.size(); ++i) {
            const auto& qi = cache.queue.items[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            ImGui::TableSetColumnIndex(0);
            if (qi.is_current) {
                ImGui::TextColored(pal.accent, ">");
            } else {
                ImGui::TextDisabled("%zu", i + 1u);
            }

            ImGui::TableSetColumnIndex(1);
            if (qi.is_current) {
                ImGui::PushStyleColor(ImGuiCol_Text, pal.accent);
            }
            if (ImGui::Selectable(qi.title.c_str(), qi.is_current)) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_PLAY_QUEUE_INDEX);
                cmd.arg_u32_a = qi.index;
                active->SendCommand(cmd);
            }
            if (qi.is_current) {
                ImGui::PopStyleColor();
            }
            if (!qi.artist.empty()) {
                ImGui::TextColored(pal.text_muted, "%s", qi.artist.c_str());
            }

            ImGui::TableSetColumnIndex(2);
            FormatDurationMs(qi.duration_ms, dur_buf, sizeof(dur_buf));
            ImGui::TextDisabled("%s", dur_buf);

            ImGui::TableSetColumnIndex(3);
            if (ImGui::Button("Remove##edmp_q_rm")) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_REMOVE_QUEUE_ITEM);
                cmd.arg_u32_a = qi.index;
                active->SendCommand(cmd);
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void RenderAudioAndSpatialPage(EdmpEngine& engine, const TelemetrySnapshot& snap,
                               const ThemePalette& pal) {
    char line[256]{};

    bool auto_ctx = snap.auto_context_transitions;
    if (ImGui::Checkbox("Auto Context Transitions (Menu / Cockpit / Suit / Station)##edmp_auto_ctx",
                        &auto_ctx)) {
        engine.SetAutoContextTransitions(auto_ctx);
    }
    ImGui::TextColored(pal.text_muted, "Player Context: %s%s",
                       PlayerContextToString(snap.player_context),
                       snap.game_music_muted ? " [In-Game Music Muted]" : "");

    ImGui::Spacing();
    ImGui::SeparatorText("Wwise Bus Mixer");

    static constexpr const char* kBusLabels[kRoutingModeCount] = {
        "Music (Main Menu / Dry)",
        "GalNet (Voice_Ship)",
        "Cockpit (Ambience)",
        "Radio (Voice_ATC)",
        "Audio Logs (Voice_Logs)",
        "Station PA (Voice_Starport)",
        "Suit (Voice_Suit)",
    };

    if (ImGui::BeginTable("##edmp_bus_tbl", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Bus", ImGuiTableColumnFlags_WidthFixed, 185.0f);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 34.0f);
        ImGui::TableSetupColumn("Volume", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Reverb", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
            const auto mode = static_cast<RoutingMode>(i);
            const bool standby = snap.bus_enabled[i] && snap.bus_volume[i] > 0.001f &&
                                 snap.bus_effective_gain[i] <= 0.0f;
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            ImGui::TableSetColumnIndex(0);
            if (standby) {
                ImGui::TextDisabled("%s (standby)", kBusLabels[i]);
            } else {
                ImGui::TextUnformatted(kBusLabels[i]);
            }

            ImGui::TableSetColumnIndex(1);
            bool bus_en = snap.bus_enabled[i];
            if (ImGui::Checkbox("##bus_en", &bus_en)) {
                engine.SetBusEnabled(mode, bus_en);
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(-1.0f);
            float bus_vol = snap.bus_volume[i];
            if (ImGui::SliderFloat("##bus_vol", &bus_vol, 0.0f, 1.0f, "%.2f")) {
                engine.SetBusVolume(mode, bus_vol);
            }

            ImGui::TableSetColumnIndex(3);
            ImGui::SetNextItemWidth(-1.0f);
            float bus_rev = snap.bus_reverb[i];
            if (ImGui::SliderFloat("##bus_rev", &bus_rev, 0.0f, 1.0f, "%.2f")) {
                engine.SetBusReverb(mode, bus_rev);
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    ImGui::SeparatorText("Spatial Audio & Environment");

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
    } else if (snap.auto_env_active_bus_id != 0u && has_spatial_bus) {
        ImGui::Text("Env Reverb: Active AuxBus 0x%08x (gain=%.2f)", snap.auto_env_active_bus_id,
                    static_cast<double>(snap.auto_env_active_gain));
    } else {
        ImGui::TextDisabled("Env Reverb: Idle / Dry");
    }

    bool vac_enabled = snap.vacuum_filter_enabled;
    bool duck_enabled = snap.covas_ducking_enabled;
    float duck_gain = snap.covas_ducking_gain;
    bool dyn_changed = false;
    if (ImGui::Checkbox("Canopy Vacuum LPF##edmp_vac", &vac_enabled)) dyn_changed = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("COVAS Voice Ducking##edmp_duck", &duck_enabled)) dyn_changed = true;
    ImGui::SetNextItemWidth(220.0f);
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
    ImGui::SetNextItemWidth(260.0f);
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
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::Combo("Cockpit Size##edmp_ship_class", &ship_class_idx, kShipClassLabels, 4)) {
        engine.SetCockpitShipClass(static_cast<ShipClassSetting>(ship_class_idx));
    }

    if (snap.active_cockpit_spatial_mode != CockpitSpatialMode::Off) {
        ImGui::Text("Spatial Live: %s (%u voices) | Ship: %s | Anchor: %s",
                    CockpitSpatialModeToString(snap.active_cockpit_spatial_mode),
                    snap.spatial_voice_count, ShipClassToString(snap.effective_ship_class),
                    CockpitAnchorKindToString(snap.cockpit_anchor_kind));
    } else if (snap.cockpit_spatial_mode != CockpitSpatialMode::Off) {
        ImGui::TextDisabled("Spatial Standby: enable Cockpit bus to activate");
    } else {
        bool spatial_3d = snap.spatial_3d_enabled;
        if (ImGui::Checkbox("Legacy 3D Offset##edmp_3d", &spatial_3d)) {
            engine.SetSpatial3D(spatial_3d, snap.emitter_offset_x, snap.emitter_offset_y,
                                snap.emitter_offset_z);
        }
    }

    bool hijack_en = snap.hijack_enabled;
    if (ImGui::Checkbox("Auto-Hijack In-Game Players (Bar 0xa64a30a2)##edmp_hijack_en",
                        &hijack_en)) {
        engine.SetHijackEnabled(hijack_en);
    }
    if (snap.hijack_active_count > 0u) {
        ImGui::Text("Hijack Active: %u (0x%llx -> 0x%llx)", snap.hijack_active_count,
                    static_cast<unsigned long long>(snap.hijack_first_orig_go),
                    static_cast<unsigned long long>(snap.hijack_first_shadow_go));
    }

    ImGui::Spacing();
    // Collapsed by default: zero Wwise telemetry clutter in the main player UI
    if (ImGui::CollapsingHeader("Diagnostics / Telemetry##edmp_diag_hdr")) {
        bool tone = snap.debug_tone_enabled;
        if (ImGui::Checkbox("440 Hz Debug Tone##edmp_tone", &tone)) {
            engine.SetDebugTestTone(tone);
        }
        ImGui::SameLine();
        if (ImGui::Button("Restart Voice / Re-bind Listener##edmp_restart")) {
            engine.RebindAndRestartVoice(WwiseRecon::CapturedListenerId());
        }

        ImGui::Text("Engine: %s | Buses: %u | PlayingID: %u | Listener: %s",
                    snap.initialized ? "Ready" : "Waiting", snap.active_bus_count, snap.playing_id,
                    snap.listener_bound ? "Bound" : "Default");
        ImGui::Text("Wwise Plugin: createP=%llu createParam=%llu pInit=%llu info=%llu term=%llu",
                    static_cast<unsigned long long>(snap.create_plugin_calls),
                    static_cast<unsigned long long>(snap.create_param_calls),
                    static_cast<unsigned long long>(snap.param_init_calls),
                    static_cast<unsigned long long>(snap.get_plugin_info_calls),
                    static_cast<unsigned long long>(snap.term_calls));
        ImGui::Text("Wwise RT: init=%llu exec=%llu frames=%llu underruns=%llu peak=%.3f",
                    static_cast<unsigned long long>(snap.init_calls),
                    static_cast<unsigned long long>(snap.execute_calls),
                    static_cast<unsigned long long>(snap.frames_read),
                    static_cast<unsigned long long>(snap.underruns),
                    static_cast<double>(snap.last_peak_abs));
        if (snap.ring_valid) {
            ImGui::Text("Audio Ring: avail=%u w=%llu r=%llu flags=0x%x srcRate=%u Hz",
                        snap.ring_available_frames,
                        static_cast<unsigned long long>(snap.ring_write_idx),
                        static_cast<unsigned long long>(snap.ring_read_idx), snap.ring_flags,
                        snap.ring_producer_sample_rate);
        } else {
            ImGui::TextDisabled("Audio Ring: inactive");
        }
        ImGui::Text("DSP Live: vac=%.2f lpf=%.0f Hz duck=%.2f helmet=%s",
                    static_cast<double>(snap.active_vacuum_depth),
                    static_cast<double>(snap.active_lpf_cutoff_hz),
                    static_cast<double>(snap.active_duck_gain), snap.helmet_on ? "On" : "Off");

        ImGui::Separator();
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
        if (ImGui::Checkbox("Manual AuxBus Override##edmp_aux_en", &aux_enabled)) aux_changed = true;
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::Combo("AuxBus ID##edmp_aux_id", &aux_idx, kCapturedAuxLabels, 4) && aux_enabled) {
            aux_changed = true;
        }
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::SliderFloat("AuxBus Gain##edmp_aux_gain", &aux_gain, 0.0f, 1.0f, "%.2f") &&
            aux_enabled) {
            aux_changed = true;
        }
        if (aux_changed) {
            const std::uint32_t bus = kCapturedAuxBuses[(aux_idx >= 0 && aux_idx < 4) ? aux_idx : 0];
            engine.SetExperimentalAuxSend(aux_enabled, bus, aux_gain);
        }

        ImGui::Separator();
        thread_local bool auditor_ui_enabled = false;
        thread_local int auditor_filter_idx = 0;
        thread_local wwise::AkGameObjectID auditor_selected_go = wwise::AK_INVALID_GAME_OBJECT;
        if (ImGui::Checkbox("Enable Live Source Auditor##edmp_auditor_en", &auditor_ui_enabled)) {
            if (!auditor_ui_enabled && WwiseRecon::Auditor().HasActiveOverrides()) {
                WwiseRecon::Auditor().ResetAll();
            }
        }
        if (auditor_ui_enabled) {
            static const char* kFilterLabels[3] = {"Nearby <25m", "Recent Events", "All"};
            ImGui::SetNextItemWidth(180.0f);
            (void)ImGui::Combo("Source Filter##edmp_aud_filter", &auditor_filter_idx,
                               kFilterLabels, 3);
            const auto aud = engine.GetAuditorSnapshot(
                static_cast<AuditorFilterMode>(std::clamp(auditor_filter_idx, 0, 2)), 64u);
            ImGui::TextDisabled("Auditor: reg=%zu shown=%zu", aud.total_registered,
                                aud.items.size());
            if (!aud.items.empty()) {
                int sel_idx = 0;
                for (std::size_t i = 0u; i < aud.items.size(); ++i) {
                    if (aud.items[i].game_obj == auditor_selected_go) {
                        sel_idx = static_cast<int>(i);
                        break;
                    }
                }
                auditor_selected_go = aud.items[static_cast<std::size_t>(sel_idx)].game_obj;
                std::vector<std::string> labels;
                std::vector<const char*> ptrs;
                labels.reserve(aud.items.size());
                ptrs.reserve(aud.items.size());
                for (const auto& it : aud.items) {
                    std::snprintf(line, sizeof(line), "0x%llx | %.40s",
                                  static_cast<unsigned long long>(it.game_obj),
                                  it.name.empty() ? "(unnamed)" : it.name.c_str());
                    labels.emplace_back(line);
                }
                for (const auto& l : labels) ptrs.push_back(l.c_str());
                if (ImGui::Combo("Emitter##edmp_aud_list", &sel_idx, ptrs.data(),
                                 static_cast<int>(ptrs.size()))) {
                    auditor_selected_go = aud.items[static_cast<std::size_t>(sel_idx)].game_obj;
                }
                const auto& cur = aud.items[static_cast<std::size_t>(sel_idx)];
                if (ImGui::Button(cur.is_solo ? "UnSolo##aud_s" : "Solo##aud_s")) {
                    engine.AuditorToggleSolo(cur.game_obj);
                }
                ImGui::SameLine();
                if (ImGui::Button(cur.is_muted ? "UnMute##aud_m" : "Mute##aud_m")) {
                    engine.AuditorToggleMute(cur.game_obj);
                }
                ImGui::SameLine();
                if (ImGui::Button("Reset All##aud_r")) {
                    engine.AuditorResetAll();
                }
            }
        }
    }
}

void RenderSettingsPage(EdmpEngine& engine, IMediaProvider* active, UiProviderCache& cache,
                        const ThemePalette& pal) {
    ImGui::SeparatorText("Overlay Appearance & Hotkey");

    static const char* kThemeLabels[3] = {
        "YouTube Music Dark",
        "Elite Amber",
        "Midnight Blue",
    };
    int theme_idx = static_cast<int>(engine.ActiveUiTheme());
    if (theme_idx < 0 || theme_idx > 2) theme_idx = 0;
    ImGui::SetNextItemWidth(240.0f);
    if (ImGui::Combo("UI Theme##edmp_ui_theme", &theme_idx, kThemeLabels, 3)) {
        engine.SetUiTheme(static_cast<UiTheme>(theme_idx));
    }

    static constexpr std::uint32_t kHotkeyVks[] = {
        0x70u, 0x71u, 0x72u, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u,
        0x78u, 0x79u, 0x7Au, 0x7Bu, 0x2Du, 0x24u, 0x23u, 0xC0u,
    };
    static const char* kHotkeyLabels[] = {
        "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8",
        "F9", "F10", "F11", "F12", "INSERT", "HOME", "END", "TILDE (~)",
    };
    constexpr int kHotkeyCount = static_cast<int>(sizeof(kHotkeyVks) / sizeof(kHotkeyVks[0]));
    const std::uint32_t cur_vk = engine.OverlayHotkey();
    int hk_idx = 5;  // F6
    for (int i = 0; i < kHotkeyCount; ++i) {
        if (kHotkeyVks[i] == cur_vk) {
            hk_idx = i;
            break;
        }
    }
    ImGui::SetNextItemWidth(240.0f);
    if (ImGui::Combo("Toggle Hotkey##edmp_hotkey", &hk_idx, kHotkeyLabels, kHotkeyCount)) {
        if (hk_idx >= 0 && hk_idx < kHotkeyCount) {
            engine.SetOverlayHotkey(kHotkeyVks[hk_idx]);
        }
    }

    ImGui::Spacing();
    ImGui::SeparatorText("Account & Authentication");
    if (!active) {
        ImGui::TextDisabled("No active provider.");
    } else {
        RenderAuthBannerIfNeeded(active, cache, pal);
        if (cache.auth.status == AuthStatus::Authenticated) {
            ImGui::TextColored(pal.status_ok, "Signed in as: %s",
                               cache.auth.account_label.empty() ? "(authenticated)"
                                                                : cache.auth.account_label.c_str());
            if (ImGui::Button("Log Out##edmp_auth_logout")) {
                active->SendCommand(MakeEdmpCommand(EDMP_CMD_LOGOUT));
            }
        } else {
            if (AccentButton("Sign In##edmp_cfg_signin", true, pal)) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_BEGIN_AUTH);
                cmd.arg_u32_a = EDMP_AUTH_METHOD_AUTO;
                active->SendCommand(cmd);
            }
            ImGui::SameLine();
            if (ImGui::Button("Manual Token##edmp_cfg_tok")) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_BEGIN_AUTH);
                cmd.arg_u32_a = EDMP_AUTH_METHOD_MANUAL_TOKEN;
                active->SendCommand(cmd);
            }
        }
    }

    if (active && !cache.settings.empty()) {
        ImGui::Spacing();
        ImGui::SeparatorText("Provider Settings");
        for (std::size_t i = 0u; i < cache.settings.size(); ++i) {
            auto& s = cache.settings[i];
            char lbl[128]{};
            std::snprintf(lbl, sizeof(lbl), "%s##edmp_ps_%zu", s.label.c_str(), i);
            if (s.type == SettingType::Bool) {
                bool val = (s.current_value_utf8 == "true" || s.current_value_utf8 == "1");
                if (ImGui::Checkbox(lbl, &val)) {
                    s.current_value_utf8 = val ? "true" : "false";
                    auto cmd = MakeEdmpCommand(EDMP_CMD_APPLY_SETTING);
                    cmd.str_arg_a = s.key.c_str();
                    cmd.str_arg_b = s.current_value_utf8.c_str();
                    active->SendCommand(cmd);
                }
            } else if (s.type == SettingType::Int || s.type == SettingType::Float) {
                float val = std::strtof(s.current_value_utf8.c_str(), nullptr);
                const char* fmt = (s.type == SettingType::Int) ? "%.0f" : "%.2f";
                ImGui::SetNextItemWidth(240.0f);
                if (ImGui::SliderFloat(lbl, &val, s.min_value, s.max_value, fmt)) {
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
                ImGui::SetNextItemWidth(240.0f);
                if (ImGui::Combo(lbl, &cur, ptrs.data(), static_cast<int>(ptrs.size()))) {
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
}

void RenderPlayerBar(EdmpEngine& engine, IMediaProvider* active, UiProviderCache& cache,
                     const TelemetrySnapshot& snap, const OverlayRenderContext* ctx,
                     const ThemePalette& pal) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.bg_player_bar);
    if (ImGui::BeginChild("##edmp_player_bar", ImVec2(0.0f, 84.0f), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        const std::uint64_t caps = active ? active->Capabilities() : 0u;

        if (ImGui::BeginTable("##edmp_pbar_tbl", 3, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Info", ImGuiTableColumnFlags_WidthStretch, 0.30f);
            ImGui::TableSetupColumn("Transport", ImGuiTableColumnFlags_WidthStretch, 0.44f);
            ImGui::TableSetupColumn("Volume", ImGuiTableColumnFlags_WidthStretch, 0.26f);
            ImGui::TableNextRow();

            // Left: 56x56 mini artwork + title/artist + Like
            ImGui::TableSetColumnIndex(0);
            void* tex = ctx ? ctx->artwork_texture_id : nullptr;
            DrawArtworkBox(tex, 56.0f, pal);
            ImGui::SameLine();
            ImGui::BeginGroup();
            const char* title = cache.meta.title.empty() ? "No Track" : cache.meta.title.c_str();
            const char* artist = cache.meta.artist.empty() ? "" : cache.meta.artist.c_str();
            ImGui::TextUnformatted(title);
            if (artist[0] != '\0') {
                ImGui::TextColored(pal.text_muted, "%s", artist);
            }
            if (active && (caps & EDMP_CAP_SUPPORTS_LIKES) != 0u) {
                const bool is_liked = (cache.pb.like_status == LikeStatus::Liked);
                if (AccentButton(is_liked ? "Liked##pb_like" : "Like##pb_like", is_liked, pal)) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_SET_LIKE);
                    cmd.arg_u32_a = is_liked ? EDMP_LIKE_NONE : EDMP_LIKE_LIKED;
                    active->SendCommand(cmd);
                }
            }
            ImGui::EndGroup();

            // Center: Shuffle, Prev, Play/Pause, Next, Repeat + Seek bar
            ImGui::TableSetColumnIndex(1);
            const float col_w = ImGui::GetContentRegionAvail().x;
            const float buttons_w = 248.0f;
            if (col_w > buttons_w) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (col_w - buttons_w) * 0.5f);
            }
            if (AccentButton("Shuf##pb_shuf", cache.pb.shuffle, pal, ImVec2(44.0f, 26.0f)) &&
                active) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_SET_SHUFFLE);
                cmd.arg_u32_a = cache.pb.shuffle ? 0u : 1u;
                active->SendCommand(cmd);
            }
            ImGui::SameLine();
            if (ImGui::Button("Prev##pb_prev", ImVec2(42.0f, 26.0f)) && active) {
                active->SendCommand(MakeEdmpCommand(EDMP_CMD_PREV));
            }
            ImGui::SameLine();
            if (AccentButton(cache.pb.is_playing ? "Pause##pb_pp" : "Play##pb_pp", true, pal,
                             ImVec2(56.0f, 26.0f)) &&
                active) {
                active->SendCommand(MakeEdmpCommand(EDMP_CMD_PLAY_PAUSE));
            }
            ImGui::SameLine();
            if (ImGui::Button("Next##pb_next", ImVec2(42.0f, 26.0f)) && active) {
                active->SendCommand(MakeEdmpCommand(EDMP_CMD_NEXT));
            }
            ImGui::SameLine();
            const char* rep_lbl = "Rep##pb_rep";
            if (cache.pb.repeat_mode == RepeatMode::All) rep_lbl = "All##pb_rep";
            if (cache.pb.repeat_mode == RepeatMode::One) rep_lbl = "One##pb_rep";
            if (AccentButton(rep_lbl, cache.pb.repeat_mode != RepeatMode::Off, pal,
                             ImVec2(38.0f, 26.0f)) &&
                active) {
                auto cmd = MakeEdmpCommand(EDMP_CMD_SET_REPEAT);
                cmd.arg_u32_a = (static_cast<std::uint32_t>(cache.pb.repeat_mode) + 1u) % 3u;
                active->SendCommand(cmd);
            }

            // Seek bar with MM:SS / MM:SS
            const bool can_seek = (active != nullptr) && ((caps & EDMP_CAP_SUPPORTS_SEEK) != 0u) &&
                                  cache.pb.duration_ms > 0u;
            float disp_sec = cache.seek_slider.DisplayValueSec(cache.pb.position_ms,
                                                               cache.pb.duration_ms);
            const std::uint64_t disp_ms =
                cache.seek_slider.is_dragging
                    ? static_cast<std::uint64_t>(std::llround(disp_sec * 1000.0f))
                    : cache.pb.position_ms;
            char pos_str[32]{};
            char dur_str[32]{};
            FormatDurationMs(disp_ms, pos_str, sizeof(pos_str));
            FormatDurationMs(cache.pb.duration_ms, dur_str, sizeof(dur_str));

            ImGui::TextDisabled("%s", pos_str);
            ImGui::SameLine();
            const float dur_text_w = ImGui::CalcTextSize(dur_str).x + 12.0f;
            ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - dur_text_w));
            ImGui::BeginDisabled(!can_seek);
            const float max_sec =
                cache.pb.duration_ms > 0u ? (static_cast<float>(cache.pb.duration_ms) / 1000.0f)
                                          : 1.0f;
            const bool changed = ImGui::SliderFloat("##pb_seek", &disp_sec, 0.0f, max_sec, "");
            const bool is_active = ImGui::IsItemActive();
            const bool is_deact = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::EndDisabled();
            if (can_seek) {
                if (const auto commit_ms = cache.seek_slider.UpdateInteraction(
                        disp_sec, changed, is_active, is_deact, cache.pb.duration_ms);
                    commit_ms.has_value()) {
                    auto cmd = MakeEdmpCommand(EDMP_CMD_SEEK_MS);
                    cmd.arg_u64 = *commit_ms;
                    active->SendCommand(cmd);
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%s", dur_str);

            // Right: Master Volume + active Wwise context badge
            ImGui::TableSetColumnIndex(2);
            float vol_pct =
                std::clamp(GetGlobalAudioState().volume.load(std::memory_order_relaxed), 0.0f, 1.0f) *
                100.0f;
            ImGui::TextDisabled("Vol");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderFloat("##pb_vol", &vol_pct, 0.0f, 100.0f, "%.0f%%")) {
                engine.SetVolumeLocal(
                    vol_pct / 100.0f,
                    GetGlobalAudioState().current_time_ms.load(std::memory_order_relaxed));
            }
            ImGui::TextColored(pal.text_muted, "Wwise: %s",
                               PlayerContextToString(snap.player_context));

            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

}  // namespace
#endif

void RenderEdmpOverlay(EdmpEngine& engine, ProviderRegistry& registry, OverlayRenderContext* ctx) {
#ifdef EDMP_HAS_IMGUI
    if (ImGui::GetCurrentContext() == nullptr) {
        return;
    }

    engine.NotifyOverlayVisible(WwiseRecon::NowMonotonicMs());

    IMediaProvider* active = registry.ActiveProvider();
    thread_local UiProviderCache cache{};
    cache.ResetForProvider(active);

    const UiTheme current_theme = engine.ActiveUiTheme();
    if (!cache.theme_applied || cache.applied_theme != current_theme) {
        ApplyOverlayTheme(current_theme);
        cache.applied_theme = current_theme;
        cache.theme_applied = true;
    }
    const ThemePalette pal = GetThemePalette(current_theme);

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
    ImGui::SetNextWindowSizeConstraints(ImVec2(760.0f, 480.0f), ImVec2(FLT_MAX, FLT_MAX));

    bool* p_open = ctx ? ctx->overlay_open : nullptr;
    constexpr ImGuiWindowFlags kWinFlags =
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("EDMP — YouTube Music", p_open, kWinFlags)) {
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float top_h = std::max(240.0f, avail.y - 92.0f);

        // Zone 1: Left navigation sidebar
        RenderSidebar(registry, active, cache, pal, connected, top_h);
        ImGui::SameLine();

        // Zone 2: Scrollable main workspace
        if (ImGui::BeginChild("##edmp_main_content", ImVec2(0.0f, top_h),
                              ImGuiChildFlags_Borders)) {
            switch (cache.active_page) {
                case NavPage::NowPlaying:
                    RenderNowPlayingPage(active, cache, ctx, pal);
                    break;
                case NavPage::Search:
                    RenderSearchPage(active, cache, pal);
                    break;
                case NavPage::Library:
                    RenderLibraryPage(active, cache, pal);
                    break;
                case NavPage::Queue:
                    RenderQueuePage(active, cache, pal);
                    break;
                case NavPage::AudioSpatial:
                    RenderAudioAndSpatialPage(engine, snap, pal);
                    break;
                case NavPage::Settings:
                    RenderSettingsPage(engine, active, cache, pal);
                    break;
            }
        }
        ImGui::EndChild();

        // Zone 3: Pinned bottom player bar (visible across all tabs)
        RenderPlayerBar(engine, active, cache, snap, ctx, pal);
    }
    ImGui::End();
#else
    (void)engine;
    (void)registry;
    (void)ctx;
#endif
}

}  // namespace edmp
