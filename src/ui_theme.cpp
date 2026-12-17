#include "ui_theme.h"

namespace edmp {

#ifdef EDMP_HAS_IMGUI
namespace {

constexpr ImVec4 Rgb(int r, int g, int b, float a = 1.0f) noexcept {
    return ImVec4(static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f,
                  static_cast<float>(b) / 255.0f, a);
}

}  // namespace

ThemePalette GetThemePalette(UiTheme theme) noexcept {
    switch (theme) {
        case UiTheme::EliteAmber:
            return ThemePalette{
                /*bg_window=*/Rgb(0x10, 0x0D, 0x0A, 0.96f),
                /*bg_panel=*/Rgb(0x19, 0x14, 0x0F, 1.00f),
                /*bg_player_bar=*/Rgb(0x14, 0x10, 0x0C, 1.00f),
                /*bg_hover=*/Rgb(0x2B, 0x21, 0x17, 1.00f),
                /*bg_active=*/Rgb(0x3D, 0x2C, 0x1A, 1.00f),
                /*border=*/Rgb(0x47, 0x33, 0x1E, 0.85f),
                /*accent=*/Rgb(0xFF, 0x71, 0x00, 1.00f),
                /*accent_hover=*/Rgb(0xFF, 0x8A, 0x2B, 1.00f),
                /*accent_active=*/Rgb(0xD9, 0x5E, 0x00, 1.00f),
                /*text_primary=*/Rgb(0xF8, 0xF3, 0xEC, 1.00f),
                /*text_muted=*/Rgb(0xA8, 0x97, 0x84, 1.00f),
                /*status_ok=*/Rgb(0x34, 0xD3, 0x99, 1.00f),
                /*status_warn=*/Rgb(0xFB, 0xBF, 0x24, 1.00f),
            };
        case UiTheme::Midnight:
            return ThemePalette{
                /*bg_window=*/Rgb(0x0B, 0x11, 0x20, 0.96f),
                /*bg_panel=*/Rgb(0x11, 0x18, 0x27, 1.00f),
                /*bg_player_bar=*/Rgb(0x0F, 0x17, 0x2A, 1.00f),
                /*bg_hover=*/Rgb(0x1E, 0x29, 0x3B, 1.00f),
                /*bg_active=*/Rgb(0x28, 0x37, 0x4E, 1.00f),
                /*border=*/Rgb(0x33, 0x41, 0x55, 0.80f),
                /*accent=*/Rgb(0x38, 0xBD, 0xF8, 1.00f),
                /*accent_hover=*/Rgb(0x5E, 0xCC, 0xFA, 1.00f),
                /*accent_active=*/Rgb(0x0E, 0xA5, 0xE9, 1.00f),
                /*text_primary=*/Rgb(0xF1, 0xF5, 0xF9, 1.00f),
                /*text_muted=*/Rgb(0x94, 0xA3, 0xB8, 1.00f),
                /*status_ok=*/Rgb(0x22, 0xC5, 0x5E, 1.00f),
                /*status_warn=*/Rgb(0xF5, 0x9E, 0x0B, 1.00f),
            };
        case UiTheme::YtmDark:
        default:
            return ThemePalette{
                /*bg_window=*/Rgb(0x0F, 0x0F, 0x0F, 0.97f),
                /*bg_panel=*/Rgb(0x18, 0x18, 0x18, 1.00f),
                /*bg_player_bar=*/Rgb(0x15, 0x15, 0x15, 1.00f),
                /*bg_hover=*/Rgb(0x24, 0x24, 0x24, 1.00f),
                /*bg_active=*/Rgb(0x30, 0x30, 0x30, 1.00f),
                /*border=*/Rgb(0x2C, 0x2C, 0x2C, 0.90f),
                /*accent=*/Rgb(0xFF, 0x00, 0x33, 1.00f),
                /*accent_hover=*/Rgb(0xFF, 0x2E, 0x55, 1.00f),
                /*accent_active=*/Rgb(0xCC, 0x00, 0x29, 1.00f),
                /*text_primary=*/Rgb(0xF5, 0xF5, 0xF5, 1.00f),
                /*text_muted=*/Rgb(0xA3, 0xA3, 0xA3, 1.00f),
                /*status_ok=*/Rgb(0x22, 0xC5, 0x5E, 1.00f),
                /*status_warn=*/Rgb(0xF5, 0x9E, 0x0B, 1.00f),
            };
    }
}

void ApplyOverlayTheme(UiTheme theme) noexcept {
    if (ImGui::GetCurrentContext() == nullptr) {
        return;
    }

    const ThemePalette p = GetThemePalette(theme);
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowRounding = 8.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 5.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;

    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.ScrollbarSize = 10.0f;
    style.GrabMinSize = 10.0f;

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = p.text_primary;
    colors[ImGuiCol_TextDisabled] = p.text_muted;
    colors[ImGuiCol_WindowBg] = p.bg_window;
    colors[ImGuiCol_ChildBg] = p.bg_panel;
    colors[ImGuiCol_PopupBg] = p.bg_panel;
    colors[ImGuiCol_Border] = p.border;
    colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

    colors[ImGuiCol_FrameBg] = p.bg_hover;
    colors[ImGuiCol_FrameBgHovered] = p.bg_active;
    colors[ImGuiCol_FrameBgActive] = p.bg_active;

    colors[ImGuiCol_TitleBg] = p.bg_panel;
    colors[ImGuiCol_TitleBgActive] = p.bg_panel;
    colors[ImGuiCol_TitleBgCollapsed] = p.bg_window;

    colors[ImGuiCol_MenuBarBg] = p.bg_panel;
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.15f);
    colors[ImGuiCol_ScrollbarGrab] = p.bg_active;
    colors[ImGuiCol_ScrollbarGrabHovered] = p.text_muted;
    colors[ImGuiCol_ScrollbarGrabActive] = p.accent;

    colors[ImGuiCol_CheckMark] = p.accent;
    colors[ImGuiCol_SliderGrab] = p.accent;
    colors[ImGuiCol_SliderGrabActive] = p.accent_hover;

    colors[ImGuiCol_Button] = p.bg_hover;
    colors[ImGuiCol_ButtonHovered] = p.bg_active;
    colors[ImGuiCol_ButtonActive] = p.accent_active;

    colors[ImGuiCol_Header] = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.22f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.35f);
    colors[ImGuiCol_HeaderActive] = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.50f);

    colors[ImGuiCol_Separator] = p.border;
    colors[ImGuiCol_SeparatorHovered] = p.accent_hover;
    colors[ImGuiCol_SeparatorActive] = p.accent;

    colors[ImGuiCol_ResizeGrip] = ImVec4(p.text_muted.x, p.text_muted.y, p.text_muted.z, 0.25f);
    colors[ImGuiCol_ResizeGripHovered] = p.accent_hover;
    colors[ImGuiCol_ResizeGripActive] = p.accent;

    colors[ImGuiCol_Tab] = p.bg_panel;
    colors[ImGuiCol_TabHovered] = p.bg_hover;
    colors[ImGuiCol_TabSelected] = p.accent;
    colors[ImGuiCol_TabDimmed] = p.bg_window;
    colors[ImGuiCol_TabDimmedSelected] = p.bg_hover;

    colors[ImGuiCol_TableHeaderBg] = p.bg_hover;
    colors[ImGuiCol_TableBorderStrong] = p.border;
    colors[ImGuiCol_TableBorderLight] = ImVec4(p.border.x, p.border.y, p.border.z, 0.45f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);

    colors[ImGuiCol_TextSelectedBg] = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.35f);
    colors[ImGuiCol_NavCursor] = p.accent;
}
#endif

}  // namespace edmp
