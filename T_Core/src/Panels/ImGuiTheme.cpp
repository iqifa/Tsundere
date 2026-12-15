#include "Panels/ImGuiTheme.h"

#include "ExternalFiles.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace Engine::ImGuiTheme
{
    namespace
    {
        ThemePreset s_ActivePreset = DefaultPreset;
        float s_FontScale = DefaultFontScale;

        constexpr ImVec4 HexRGB(uint32_t rgb, float alpha = 1.0f)
        {
            return ImVec4(
                static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
                static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
                static_cast<float>(rgb & 0xFF) / 255.0f,
                alpha);
        }

        void ApplyModernMetrics(ImGuiStyle& style, bool squareTabs)
        {
            style.Alpha = 1.0f;
            style.DisabledAlpha = 0.55f;

            style.WindowPadding = ImVec2(10.0f, 8.0f);
            style.FramePadding = ImVec2(8.0f, 4.0f);
            style.CellPadding = ImVec2(6.0f, 4.0f);
            style.ItemSpacing = ImVec2(8.0f, 5.0f);
            style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
            style.IndentSpacing = 18.0f;
            style.ScrollbarSize = 11.0f;
            style.GrabMinSize = 10.0f;

            style.WindowBorderSize = 1.0f;
            style.ChildBorderSize = 1.0f;
            style.PopupBorderSize = 1.0f;
            style.FrameBorderSize = 1.0f;
            style.TabBorderSize = 0.0f;
            style.TabBarBorderSize = 1.0f;
            style.TabBarOverlineSize = 2.0f;
            style.DockingSeparatorSize = 1.0f;
            style.SeparatorTextBorderSize = 1.0f;

            const bool viewportsEnabled =
                (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0;
            style.WindowRounding = viewportsEnabled ? 0.0f : 4.0f;
            style.ChildRounding = 4.0f;
            style.FrameRounding = 4.0f;
            style.PopupRounding = 5.0f;
            style.ScrollbarRounding = 4.0f;
            style.GrabRounding = 3.0f;
            style.TabRounding = squareTabs ? 0.0f : 4.0f;

            style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
            style.WindowMenuButtonPosition = ImGuiDir_None;
            style.ColorButtonPosition = ImGuiDir_Right;
            style.ButtonTextAlign = ImVec2(0.5f, 0.5f);
            style.SelectableTextAlign = ImVec2(0.0f, 0.5f);

            style.TreeLinesFlags = ImGuiTreeNodeFlags_DrawLinesToNodes;
            style.TreeLinesSize = 1.0f;
            style.TreeLinesRounding = 2.0f;

            style.AntiAliasedLines = true;
            style.AntiAliasedLinesUseTex = true;
            style.AntiAliasedFill = true;
        }

        void ApplyVSCodeDarkModern(ImGuiStyle& style)
        {
            ImGui::StyleColorsDark(&style);
            ApplyModernMetrics(style, true);

            ImVec4* c = style.Colors;
            c[ImGuiCol_Text]                      = HexRGB(0xCCCCCC);
            c[ImGuiCol_TextDisabled]              = HexRGB(0x7D7D7D);
            c[ImGuiCol_WindowBg]                  = HexRGB(0x1F1F1F);
            c[ImGuiCol_ChildBg]                   = HexRGB(0x181818);
            c[ImGuiCol_PopupBg]                   = HexRGB(0x1F1F1F, 0.98f);
            c[ImGuiCol_Border]                    = HexRGB(0x2E2E2E);
            c[ImGuiCol_BorderShadow]              = HexRGB(0x000000, 0.00f);

            c[ImGuiCol_FrameBg]                   = HexRGB(0x2B2B2B);
            c[ImGuiCol_FrameBgHovered]            = HexRGB(0x343434);
            c[ImGuiCol_FrameBgActive]             = HexRGB(0x3C3C3C);

            c[ImGuiCol_TitleBg]                   = HexRGB(0x181818);
            c[ImGuiCol_TitleBgActive]             = HexRGB(0x181818);
            c[ImGuiCol_TitleBgCollapsed]          = HexRGB(0x181818, 0.85f);
            c[ImGuiCol_MenuBarBg]                 = HexRGB(0x181818);

            c[ImGuiCol_ScrollbarBg]               = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_ScrollbarGrab]             = HexRGB(0x797979, 0.35f);
            c[ImGuiCol_ScrollbarGrabHovered]      = HexRGB(0x8C8C8C, 0.55f);
            c[ImGuiCol_ScrollbarGrabActive]       = HexRGB(0xBFBFBF, 0.65f);

            c[ImGuiCol_CheckMark]                 = HexRGB(0x3794FF);
            c[ImGuiCol_SliderGrab]                = HexRGB(0x0078D4);
            c[ImGuiCol_SliderGrabActive]          = HexRGB(0x2B98F0);

            c[ImGuiCol_Button]                    = HexRGB(0x2D2D2D);
            c[ImGuiCol_ButtonHovered]             = HexRGB(0x3A3D41);
            c[ImGuiCol_ButtonActive]              = HexRGB(0x0078D4);

            c[ImGuiCol_Header]                    = HexRGB(0x252526);
            c[ImGuiCol_HeaderHovered]             = HexRGB(0x2A2D2E);
            c[ImGuiCol_HeaderActive]              = HexRGB(0x04395E);

            c[ImGuiCol_Separator]                 = HexRGB(0x2B2B2B);
            c[ImGuiCol_SeparatorHovered]          = HexRGB(0x0078D4, 0.80f);
            c[ImGuiCol_SeparatorActive]           = HexRGB(0x0078D4);

            c[ImGuiCol_ResizeGrip]                = HexRGB(0x454545, 0.30f);
            c[ImGuiCol_ResizeGripHovered]         = HexRGB(0x0078D4, 0.70f);
            c[ImGuiCol_ResizeGripActive]          = HexRGB(0x0078D4);

            c[ImGuiCol_InputTextCursor]           = HexRGB(0xAEAFAD);

            c[ImGuiCol_Tab]                       = HexRGB(0x181818);
            c[ImGuiCol_TabHovered]                = HexRGB(0x242424);
            c[ImGuiCol_TabSelected]               = HexRGB(0x1F1F1F);
            c[ImGuiCol_TabSelectedOverline]       = HexRGB(0x0078D4);
            c[ImGuiCol_TabDimmed]                 = HexRGB(0x181818);
            c[ImGuiCol_TabDimmedSelected]         = HexRGB(0x1F1F1F);
            c[ImGuiCol_TabDimmedSelectedOverline] = HexRGB(0x3C3C3C, 0.80f);

            c[ImGuiCol_DockingPreview]            = HexRGB(0x0078D4, 0.45f);
            c[ImGuiCol_DockingEmptyBg]            = HexRGB(0x181818);

            c[ImGuiCol_PlotLines]                 = HexRGB(0x3794FF);
            c[ImGuiCol_PlotLinesHovered]          = HexRGB(0x6CB6FF);
            c[ImGuiCol_PlotHistogram]             = HexRGB(0x0078D4);
            c[ImGuiCol_PlotHistogramHovered]      = HexRGB(0x2B98F0);

            c[ImGuiCol_TableHeaderBg]             = HexRGB(0x252526);
            c[ImGuiCol_TableBorderStrong]         = HexRGB(0x313131);
            c[ImGuiCol_TableBorderLight]          = HexRGB(0x262626);
            c[ImGuiCol_TableRowBg]                = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_TableRowBgAlt]             = HexRGB(0xFFFFFF, 0.025f);

            c[ImGuiCol_TextLink]                  = HexRGB(0x3794FF);
            c[ImGuiCol_TextSelectedBg]            = HexRGB(0x264F78, 0.85f);
            c[ImGuiCol_TreeLines]                 = HexRGB(0x383838);
            c[ImGuiCol_DragDropTarget]            = HexRGB(0x0078D4);
            c[ImGuiCol_NavCursor]                 = HexRGB(0x0078D4);
            c[ImGuiCol_NavWindowingHighlight]     = HexRGB(0xFFFFFF, 0.70f);
            c[ImGuiCol_NavWindowingDimBg]         = HexRGB(0x000000, 0.40f);
            c[ImGuiCol_ModalWindowDimBg]          = HexRGB(0x000000, 0.55f);
        }

        void ApplyVSCodeDarkPlus(ImGuiStyle& style)
        {
            ImGui::StyleColorsDark(&style);
            ApplyModernMetrics(style, true);

            ImVec4* c = style.Colors;
            c[ImGuiCol_Text]                      = HexRGB(0xD4D4D4);
            c[ImGuiCol_TextDisabled]              = HexRGB(0x808080);
            c[ImGuiCol_WindowBg]                  = HexRGB(0x1E1E1E);
            c[ImGuiCol_ChildBg]                   = HexRGB(0x252526);
            c[ImGuiCol_PopupBg]                   = HexRGB(0x252526, 0.98f);
            c[ImGuiCol_Border]                    = HexRGB(0x3C3C3C);
            c[ImGuiCol_BorderShadow]              = HexRGB(0x000000, 0.00f);

            c[ImGuiCol_FrameBg]                   = HexRGB(0x3C3C3C);
            c[ImGuiCol_FrameBgHovered]            = HexRGB(0x464647);
            c[ImGuiCol_FrameBgActive]             = HexRGB(0x505052);

            c[ImGuiCol_TitleBg]                   = HexRGB(0x252526);
            c[ImGuiCol_TitleBgActive]             = HexRGB(0x2D2D2D);
            c[ImGuiCol_TitleBgCollapsed]          = HexRGB(0x252526, 0.85f);
            c[ImGuiCol_MenuBarBg]                 = HexRGB(0x3C3C3C);

            c[ImGuiCol_ScrollbarBg]               = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_ScrollbarGrab]             = HexRGB(0x797979, 0.40f);
            c[ImGuiCol_ScrollbarGrabHovered]      = HexRGB(0x646464, 0.70f);
            c[ImGuiCol_ScrollbarGrabActive]       = HexRGB(0xBFBFBF, 0.45f);

            c[ImGuiCol_CheckMark]                 = HexRGB(0x3794FF);
            c[ImGuiCol_SliderGrab]                = HexRGB(0x007ACC);
            c[ImGuiCol_SliderGrabActive]          = HexRGB(0x1B8EDB);

            c[ImGuiCol_Button]                    = HexRGB(0x333333);
            c[ImGuiCol_ButtonHovered]             = HexRGB(0x424242);
            c[ImGuiCol_ButtonActive]              = HexRGB(0x007ACC);

            c[ImGuiCol_Header]                    = HexRGB(0x2A2D2E);
            c[ImGuiCol_HeaderHovered]             = HexRGB(0x37373D);
            c[ImGuiCol_HeaderActive]              = HexRGB(0x094771);

            c[ImGuiCol_Separator]                 = HexRGB(0x383838);
            c[ImGuiCol_SeparatorHovered]          = HexRGB(0x007ACC, 0.80f);
            c[ImGuiCol_SeparatorActive]           = HexRGB(0x007ACC);

            c[ImGuiCol_ResizeGrip]                = HexRGB(0x4D4D4D, 0.30f);
            c[ImGuiCol_ResizeGripHovered]         = HexRGB(0x007ACC, 0.70f);
            c[ImGuiCol_ResizeGripActive]          = HexRGB(0x007ACC);

            c[ImGuiCol_InputTextCursor]           = HexRGB(0xAEAFAD);

            c[ImGuiCol_Tab]                       = HexRGB(0x2D2D2D);
            c[ImGuiCol_TabHovered]                = HexRGB(0x383838);
            c[ImGuiCol_TabSelected]               = HexRGB(0x1E1E1E);
            c[ImGuiCol_TabSelectedOverline]       = HexRGB(0x007ACC);
            c[ImGuiCol_TabDimmed]                 = HexRGB(0x252526);
            c[ImGuiCol_TabDimmedSelected]         = HexRGB(0x1E1E1E);
            c[ImGuiCol_TabDimmedSelectedOverline] = HexRGB(0x454545, 0.80f);

            c[ImGuiCol_DockingPreview]            = HexRGB(0x007ACC, 0.45f);
            c[ImGuiCol_DockingEmptyBg]            = HexRGB(0x252526);

            c[ImGuiCol_PlotLines]                 = HexRGB(0x3794FF);
            c[ImGuiCol_PlotLinesHovered]          = HexRGB(0x6CB6FF);
            c[ImGuiCol_PlotHistogram]             = HexRGB(0x007ACC);
            c[ImGuiCol_PlotHistogramHovered]      = HexRGB(0x1B8EDB);

            c[ImGuiCol_TableHeaderBg]             = HexRGB(0x2D2D2D);
            c[ImGuiCol_TableBorderStrong]         = HexRGB(0x3E3E42);
            c[ImGuiCol_TableBorderLight]          = HexRGB(0x303033);
            c[ImGuiCol_TableRowBg]                = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_TableRowBgAlt]             = HexRGB(0xFFFFFF, 0.03f);

            c[ImGuiCol_TextLink]                  = HexRGB(0x3794FF);
            c[ImGuiCol_TextSelectedBg]            = HexRGB(0x264F78, 0.85f);
            c[ImGuiCol_TreeLines]                 = HexRGB(0x404040);
            c[ImGuiCol_DragDropTarget]            = HexRGB(0x007ACC);
            c[ImGuiCol_NavCursor]                 = HexRGB(0x007ACC);
            c[ImGuiCol_NavWindowingHighlight]     = HexRGB(0xFFFFFF, 0.70f);
            c[ImGuiCol_NavWindowingDimBg]         = HexRGB(0x000000, 0.40f);
            c[ImGuiCol_ModalWindowDimBg]          = HexRGB(0x000000, 0.55f);
        }

        void ApplyVSCodeLightModern(ImGuiStyle& style)
        {
            ImGui::StyleColorsLight(&style);
            ApplyModernMetrics(style, true);

            ImVec4* c = style.Colors;
            c[ImGuiCol_Text]                      = HexRGB(0x3B3B3B);
            c[ImGuiCol_TextDisabled]              = HexRGB(0x8A8A8A);
            c[ImGuiCol_WindowBg]                  = HexRGB(0xFFFFFF);
            c[ImGuiCol_ChildBg]                   = HexRGB(0xF8F8F8);
            c[ImGuiCol_PopupBg]                   = HexRGB(0xFFFFFF, 0.99f);
            c[ImGuiCol_Border]                    = HexRGB(0xE0E0E0);
            c[ImGuiCol_BorderShadow]              = HexRGB(0x000000, 0.00f);

            c[ImGuiCol_FrameBg]                   = HexRGB(0xF3F3F3);
            c[ImGuiCol_FrameBgHovered]            = HexRGB(0xEAEAEA);
            c[ImGuiCol_FrameBgActive]             = HexRGB(0xE0E0E0);

            c[ImGuiCol_TitleBg]                   = HexRGB(0xF3F3F3);
            c[ImGuiCol_TitleBgActive]             = HexRGB(0xF3F3F3);
            c[ImGuiCol_TitleBgCollapsed]          = HexRGB(0xF3F3F3, 0.85f);
            c[ImGuiCol_MenuBarBg]                 = HexRGB(0xF8F8F8);

            c[ImGuiCol_ScrollbarBg]               = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_ScrollbarGrab]             = HexRGB(0x646464, 0.30f);
            c[ImGuiCol_ScrollbarGrabHovered]      = HexRGB(0x646464, 0.50f);
            c[ImGuiCol_ScrollbarGrabActive]       = HexRGB(0x000000, 0.55f);

            c[ImGuiCol_CheckMark]                 = HexRGB(0x005FB8);
            c[ImGuiCol_SliderGrab]                = HexRGB(0x005FB8);
            c[ImGuiCol_SliderGrabActive]          = HexRGB(0x004B94);

            c[ImGuiCol_Button]                    = HexRGB(0xECECEC);
            c[ImGuiCol_ButtonHovered]             = HexRGB(0xE0E0E0);
            c[ImGuiCol_ButtonActive]              = HexRGB(0xCCE4F7);

            c[ImGuiCol_Header]                    = HexRGB(0xF2F2F2);
            c[ImGuiCol_HeaderHovered]             = HexRGB(0xE8E8E8);
            c[ImGuiCol_HeaderActive]              = HexRGB(0xD6EBFF);

            c[ImGuiCol_Separator]                 = HexRGB(0xE5E5E5);
            c[ImGuiCol_SeparatorHovered]          = HexRGB(0x005FB8, 0.78f);
            c[ImGuiCol_SeparatorActive]           = HexRGB(0x005FB8);

            c[ImGuiCol_ResizeGrip]                = HexRGB(0xB0B0B0, 0.35f);
            c[ImGuiCol_ResizeGripHovered]         = HexRGB(0x005FB8, 0.65f);
            c[ImGuiCol_ResizeGripActive]          = HexRGB(0x005FB8);

            c[ImGuiCol_InputTextCursor]           = HexRGB(0x000000);

            c[ImGuiCol_Tab]                       = HexRGB(0xF3F3F3);
            c[ImGuiCol_TabHovered]                = HexRGB(0xEAEAEA);
            c[ImGuiCol_TabSelected]               = HexRGB(0xFFFFFF);
            c[ImGuiCol_TabSelectedOverline]       = HexRGB(0x005FB8);
            c[ImGuiCol_TabDimmed]                 = HexRGB(0xF3F3F3);
            c[ImGuiCol_TabDimmedSelected]         = HexRGB(0xFFFFFF);
            c[ImGuiCol_TabDimmedSelectedOverline] = HexRGB(0xC8C8C8);

            c[ImGuiCol_DockingPreview]            = HexRGB(0x005FB8, 0.35f);
            c[ImGuiCol_DockingEmptyBg]            = HexRGB(0xF3F3F3);

            c[ImGuiCol_PlotLines]                 = HexRGB(0x005FB8);
            c[ImGuiCol_PlotLinesHovered]          = HexRGB(0x026EC1);
            c[ImGuiCol_PlotHistogram]             = HexRGB(0x005FB8);
            c[ImGuiCol_PlotHistogramHovered]      = HexRGB(0x026EC1);

            c[ImGuiCol_TableHeaderBg]             = HexRGB(0xF3F3F3);
            c[ImGuiCol_TableBorderStrong]         = HexRGB(0xDCDCDC);
            c[ImGuiCol_TableBorderLight]          = HexRGB(0xEAEAEA);
            c[ImGuiCol_TableRowBg]                = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_TableRowBgAlt]             = HexRGB(0x000000, 0.025f);

            c[ImGuiCol_TextLink]                  = HexRGB(0x005FB8);
            c[ImGuiCol_TextSelectedBg]            = HexRGB(0xADD6FF, 0.85f);
            c[ImGuiCol_TreeLines]                 = HexRGB(0xD4D4D4);
            c[ImGuiCol_DragDropTarget]            = HexRGB(0x005FB8);
            c[ImGuiCol_NavCursor]                 = HexRGB(0x005FB8);
            c[ImGuiCol_NavWindowingHighlight]     = HexRGB(0x005FB8, 0.70f);
            c[ImGuiCol_NavWindowingDimBg]         = HexRGB(0x000000, 0.20f);
            c[ImGuiCol_ModalWindowDimBg]          = HexRGB(0x000000, 0.30f);
        }

        void ApplyCatppuccinMocha(ImGuiStyle& style)
        {
            ImGui::StyleColorsDark(&style);
            ApplyModernMetrics(style, false);

            ImVec4* c = style.Colors;
            c[ImGuiCol_Text]                      = HexRGB(0xCDD6F4);
            c[ImGuiCol_TextDisabled]              = HexRGB(0x7F849C);
            c[ImGuiCol_WindowBg]                  = HexRGB(0x1E1E2E);
            c[ImGuiCol_ChildBg]                   = HexRGB(0x181825);
            c[ImGuiCol_PopupBg]                   = HexRGB(0x1E1E2E, 0.98f);
            c[ImGuiCol_Border]                    = HexRGB(0x313244);
            c[ImGuiCol_BorderShadow]              = HexRGB(0x000000, 0.00f);

            c[ImGuiCol_FrameBg]                   = HexRGB(0x313244);
            c[ImGuiCol_FrameBgHovered]            = HexRGB(0x45475A);
            c[ImGuiCol_FrameBgActive]             = HexRGB(0x585B70);

            c[ImGuiCol_TitleBg]                   = HexRGB(0x11111B);
            c[ImGuiCol_TitleBgActive]             = HexRGB(0x181825);
            c[ImGuiCol_TitleBgCollapsed]          = HexRGB(0x11111B, 0.85f);
            c[ImGuiCol_MenuBarBg]                 = HexRGB(0x181825);

            c[ImGuiCol_ScrollbarBg]               = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_ScrollbarGrab]             = HexRGB(0x585B70, 0.50f);
            c[ImGuiCol_ScrollbarGrabHovered]      = HexRGB(0x6C7086, 0.70f);
            c[ImGuiCol_ScrollbarGrabActive]       = HexRGB(0x89B4FA, 0.80f);

            c[ImGuiCol_CheckMark]                 = HexRGB(0x89B4FA);
            c[ImGuiCol_SliderGrab]                = HexRGB(0x89B4FA);
            c[ImGuiCol_SliderGrabActive]          = HexRGB(0xB4BEFE);

            c[ImGuiCol_Button]                    = HexRGB(0x313244);
            c[ImGuiCol_ButtonHovered]             = HexRGB(0x45475A);
            c[ImGuiCol_ButtonActive]              = HexRGB(0x89B4FA, 0.75f);

            c[ImGuiCol_Header]                    = HexRGB(0x28283B);
            c[ImGuiCol_HeaderHovered]             = HexRGB(0x313244);
            c[ImGuiCol_HeaderActive]              = HexRGB(0x45475A);

            c[ImGuiCol_Separator]                 = HexRGB(0x313244);
            c[ImGuiCol_SeparatorHovered]          = HexRGB(0x89B4FA, 0.80f);
            c[ImGuiCol_SeparatorActive]           = HexRGB(0x89B4FA);

            c[ImGuiCol_ResizeGrip]                = HexRGB(0x45475A, 0.35f);
            c[ImGuiCol_ResizeGripHovered]         = HexRGB(0x89B4FA, 0.70f);
            c[ImGuiCol_ResizeGripActive]          = HexRGB(0x89B4FA);

            c[ImGuiCol_InputTextCursor]           = HexRGB(0xF5E0DC);

            c[ImGuiCol_Tab]                       = HexRGB(0x181825);
            c[ImGuiCol_TabHovered]                = HexRGB(0x313244);
            c[ImGuiCol_TabSelected]               = HexRGB(0x1E1E2E);
            c[ImGuiCol_TabSelectedOverline]       = HexRGB(0x89B4FA);
            c[ImGuiCol_TabDimmed]                 = HexRGB(0x181825);
            c[ImGuiCol_TabDimmedSelected]         = HexRGB(0x1E1E2E);
            c[ImGuiCol_TabDimmedSelectedOverline] = HexRGB(0x45475A, 0.80f);

            c[ImGuiCol_DockingPreview]            = HexRGB(0x89B4FA, 0.45f);
            c[ImGuiCol_DockingEmptyBg]            = HexRGB(0x11111B);

            c[ImGuiCol_PlotLines]                 = HexRGB(0x89B4FA);
            c[ImGuiCol_PlotLinesHovered]          = HexRGB(0xFAB387);
            c[ImGuiCol_PlotHistogram]             = HexRGB(0x74C7EC);
            c[ImGuiCol_PlotHistogramHovered]      = HexRGB(0x89B4FA);

            c[ImGuiCol_TableHeaderBg]             = HexRGB(0x28283B);
            c[ImGuiCol_TableBorderStrong]         = HexRGB(0x45475A);
            c[ImGuiCol_TableBorderLight]          = HexRGB(0x313244);
            c[ImGuiCol_TableRowBg]                = HexRGB(0x000000, 0.00f);
            c[ImGuiCol_TableRowBgAlt]             = HexRGB(0xCDD6F4, 0.03f);

            c[ImGuiCol_TextLink]                  = HexRGB(0x89B4FA);
            c[ImGuiCol_TextSelectedBg]            = HexRGB(0x89B4FA, 0.30f);
            c[ImGuiCol_TreeLines]                 = HexRGB(0x45475A);
            c[ImGuiCol_DragDropTarget]            = HexRGB(0xA6E3A1);
            c[ImGuiCol_NavCursor]                 = HexRGB(0x89B4FA);
            c[ImGuiCol_NavWindowingHighlight]     = HexRGB(0xCDD6F4, 0.70f);
            c[ImGuiCol_NavWindowingDimBg]         = HexRGB(0x11111B, 0.45f);
            c[ImGuiCol_ModalWindowDimBg]          = HexRGB(0x11111B, 0.60f);
        }

        void ApplyImGuiClassicDark(ImGuiStyle& style)
        {
            ImGui::StyleColorsDark(&style);
            if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
            {
                style.WindowRounding = 0.0f;
                style.Colors[ImGuiCol_WindowBg].w = 1.0f;
            }
        }

        void ApplyActiveStyleToContext()
        {
            if (!ImGui::GetCurrentContext())
                return;

            ImGuiStyle& style = ImGui::GetStyle();
            style = ImGuiStyle();
            switch (s_ActivePreset)
            {
            case ThemePreset::VSCodeDarkModern:
                ApplyVSCodeDarkModern(style);
                break;
            case ThemePreset::VSCodeDarkPlus:
                ApplyVSCodeDarkPlus(style);
                break;
            case ThemePreset::VSCodeLightModern:
                ApplyVSCodeLightModern(style);
                break;
            case ThemePreset::CatppuccinMocha:
                ApplyCatppuccinMocha(style);
                break;
            case ThemePreset::ImGuiClassicDark:
            default:
                ApplyImGuiClassicDark(style);
                break;
            }

            style.FontScaleMain = s_FontScale;
        }

        void ConfigureFonts()
        {
            ImGuiIO& io = ImGui::GetIO();
            io.Fonts->Clear();

            constexpr float kBaseFontSize = 16.0f;
            const char* primaryCandidates[] = {
                "C:/Windows/Fonts/segoeui.ttf",
                "C:/Windows/Fonts/arial.ttf"
            };

            ImFont* primary = nullptr;
            for (const char* path : primaryCandidates)
            {
                std::error_code ec;
                if (!std::filesystem::exists(path, ec))
                    continue;

                ImFontConfig cfg;
                cfg.OversampleH = 2;
                cfg.OversampleV = 1;
                cfg.PixelSnapH = true;
                cfg.Flags |= ImFontFlags_NoLoadError;
                primary = io.Fonts->AddFontFromFileTTF(path, kBaseFontSize, &cfg);
                if (primary)
                    break;
            }

            if (primary)
            {
                const char* cjkCandidates[] = {
                    "C:/Windows/Fonts/msyh.ttc",
                    "C:/Windows/Fonts/msyh.ttf"
                };
                for (const char* path : cjkCandidates)
                {
                    std::error_code ec;
                    if (!std::filesystem::exists(path, ec))
                        continue;

                    ImFontConfig mergeCfg;
                    mergeCfg.MergeMode = true;
                    mergeCfg.FontNo = 0;
                    mergeCfg.OversampleH = 1;
                    mergeCfg.OversampleV = 1;
                    mergeCfg.PixelSnapH = true;
                    mergeCfg.Flags |= ImFontFlags_NoLoadError;
                    if (io.Fonts->AddFontFromFileTTF(path, kBaseFontSize, &mergeCfg))
                        break;
                }
                io.FontDefault = primary;
            }
            else
            {
                io.Fonts->AddFontDefault();
            }
        }
    }

    void ApplyOnContextInit()
    {
        if (!ImGui::GetCurrentContext())
            return;

        ConfigureFonts();
        ApplyActiveStyleToContext();
    }

    ThemePreset GetPreset()
    {
        return s_ActivePreset;
    }

    void SetPreset(ThemePreset preset)
    {
        const int idx = static_cast<int>(preset);
        if (idx < 0 || idx >= static_cast<int>(ThemePreset::Count))
            preset = DefaultPreset;

        s_ActivePreset = preset;
        ApplyActiveStyleToContext();
    }

    float GetFontScale()
    {
        return s_FontScale;
    }

    bool SetFontScale(float scale)
    {
        if (!std::isfinite(scale) || scale < MinFontScale || scale > MaxFontScale)
            return false;

        s_FontScale = scale;
        if (ImGui::GetCurrentContext())
            ImGui::GetStyle().FontScaleMain = s_FontScale;
        return true;
    }

    bool IsLightTheme(ThemePreset preset)
    {
        return preset == ThemePreset::VSCodeLightModern;
    }

    bool IsCurrentThemeLight()
    {
        return IsLightTheme(s_ActivePreset);
    }

    int GetPresetCount()
    {
        return static_cast<int>(ThemePreset::Count);
    }

    const char* PresetDisplayName(ThemePreset preset)
    {
        switch (preset)
        {
        case ThemePreset::VSCodeDarkModern:  return "VS Code Dark Modern";
        case ThemePreset::VSCodeDarkPlus:    return "VS Code Dark+";
        case ThemePreset::VSCodeLightModern: return "VS Code Light Modern";
        case ThemePreset::CatppuccinMocha:   return "Catppuccin Mocha";
        case ThemePreset::ImGuiClassicDark:  return "ImGui Classic Dark";
        default:                             return "VS Code Dark Modern";
        }
    }

    const char* PresetToKey(ThemePreset preset)
    {
        switch (preset)
        {
        case ThemePreset::VSCodeDarkModern:  return "vscode_dark_modern";
        case ThemePreset::VSCodeDarkPlus:    return "vscode_dark_plus";
        case ThemePreset::VSCodeLightModern: return "vscode_light_modern";
        case ThemePreset::CatppuccinMocha:   return "catppuccin_mocha";
        case ThemePreset::ImGuiClassicDark:  return "imgui_classic_dark";
        default:                             return "vscode_dark_modern";
        }
    }

    bool PresetFromKey(const std::string& key, ThemePreset& outPreset)
    {
        for (int i = 0; i < GetPresetCount(); ++i)
        {
            const auto candidate = static_cast<ThemePreset>(i);
            if (key == PresetToKey(candidate))
            {
                outPreset = candidate;
                return true;
            }
        }
        return false;
    }
}
