#pragma once

#include "config.h"

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#endif

namespace edmp {

#ifdef EDMP_HAS_IMGUI
struct ThemePalette {
    ImVec4 bg_window;
    ImVec4 bg_panel;
    ImVec4 bg_player_bar;
    ImVec4 bg_hover;
    ImVec4 bg_active;
    ImVec4 border;
    ImVec4 accent;
    ImVec4 accent_hover;
    ImVec4 accent_active;
    ImVec4 text_primary;
    ImVec4 text_muted;
    ImVec4 status_ok;
    ImVec4 status_warn;
};

[[nodiscard]] ThemePalette GetThemePalette(UiTheme theme) noexcept;
void ApplyOverlayTheme(UiTheme theme) noexcept;
#endif

}  // namespace edmp
