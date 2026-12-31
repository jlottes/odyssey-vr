#pragma once

// How the options menu (F11) looks and where its window stands. The look is that of the menu of the
// author's mod for Assassin's Creed (2008).

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <imgui.h>

namespace menulook {
    // Windows' own letters, drawn at the size they are shown at (imgui's built-in ones are 13 pixels
    // high and were enlarged). False: no such file here, imgui's own are used.
    inline bool apply() {
        auto& io = ImGui::GetIO();
        char font[MAX_PATH + 32]{};
        const UINT n = GetWindowsDirectoryA(font, MAX_PATH);
        strcpy_s(font + n, sizeof(font) - n, "\\Fonts\\segoeui.ttf");
        const bool own = GetFileAttributesA(font) != INVALID_FILE_ATTRIBUTES && io.Fonts->AddFontFromFileTTF(font, 30.0f) != nullptr;
        if (!own) {
            ImFontConfig c{};
            c.SizePixels = 26.0f;
            io.Fonts->AddFontDefault(&c);
        }
        auto& style = ImGui::GetStyle();
        ImGui::StyleColorsDark(&style);
        style.ScaleAllSizes(1.8f);
        style.WindowRounding = 12.0f;
        style.FrameRounding = 6.0f;
        style.GrabRounding = 6.0f;
        style.MouseCursorScale = 2.0f; // (also the game's own pointer, where the mod draws it)
        style.Colors[ImGuiCol_WindowBg] = { 0.05f, 0.06f, 0.08f, 0.94f };
        style.Colors[ImGuiCol_TitleBg] = { 0.05f, 0.06f, 0.08f, 0.94f };
        style.Colors[ImGuiCol_TitleBgActive] = { 0.10f, 0.13f, 0.18f, 1.0f };
        style.Colors[ImGuiCol_TextDisabled] = { 0.62f, 0.65f, 0.70f, 1.0f };
        return own;
    }

    // Before the window is begun: in the middle of what is seen until it has been moved by hand, then
    // where it was put. `middle`: how far down the picture straight ahead is, of its height.
    struct Place {
        ImVec2 put{ -1.0f, -1.0f };
        bool   moved{ false };
        void before(float middle) {
            const auto&  display = ImGui::GetIO().DisplaySize;
            const ImVec2 size{ std::floor((std::min)(1280.0f, display.x * 0.6f)), std::floor((std::min)(1300.0f, display.y * 0.6f)) };
            const ImVec2 at{ std::floor((display.x - size.x) * 0.5f), std::floor((std::max)(0.0f, display.y * middle - size.y * 0.5f)) };
            if (!moved && (at.x != put.x || at.y != put.y)) {
                put = at;
                ImGui::SetNextWindowPos(at);
                ImGui::SetNextWindowSize(size);
            }
        }
        void after() { // (inside Begin/End)
            const auto at = ImGui::GetWindowPos();
            moved = moved || at.x != put.x || at.y != put.y;
        }
    };
}
