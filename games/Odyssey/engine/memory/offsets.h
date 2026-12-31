#pragma once
#include "memory/memory_mul.h"

namespace memory
{

    inline uintptr_t calc_projection_fn_addr() {
        static const auto pattern = "48 89 E0 53 48 81 EC 90 00 00 00 0F 29 70 E8 48 89 CB F3";
        static auto addr    = FuncRelocation("calc_projection_fn_addr", pattern, 0xbd325a0);
        return addr;
    }

    inline uintptr_t on_calc_mvp_fn_addr() {
        static const auto pattern = "48 89 E0 55 53 56 57 41 54 41 55 41 56 41 57 48 8D A8 C8";
        static auto addr    = FuncRelocation("on_calc_mvp_fn_addr", pattern, 0xbdff5b0);
        return  addr;
    }

//    inline uintptr_t on_begin_frame_fn_addr() {
//        return (uintptr_t) g_mod + 0x1a037e0;
//    }

    inline uintptr_t on_task_fn_addr() {
        static const auto pattern = "40 53 48 83 EC 20 48 8B D9 48 81 C1 00 01 00 00 48 83 39 00 75 07 48 83 79 08 00 74 09 48 8B 11 48 8B 41 20 FF D0 48 8D";
        static auto addr    = FuncRelocation("on_task_fn_addr", pattern, 0xa4a250);
        return addr;
    }

//    inline uintptr_t on_frame_fn_addr() {
//        return (uintptr_t) g_mod + 0x1922810;
//    }

    inline uintptr_t g_current_ui_pointer_addr() {
        static const auto pattern = "48 89 1D ? ? ? ? E8 ? ? ? ? 48 8B 7C 24 38";
        static auto addr    = InstructionRelocation("g_current_ui_pointer_addr", pattern, 3, 7, 0x50A0D38);
        return addr;
    }

    inline uintptr_t g_hud_overlay_pointer() {
        static const auto pattern = "4C 8D 0D ? ? ? ? 66 66 0F 1F 84 00 00 00 00 00 48 8D 41 B4";
        static auto addr    = InstructionRelocation("g_hud_overlay_pointer", pattern, 3, 7, 0x56C0CD0);
        return addr;
    }

    /*
     * get forward vector from camera node for aiming calculations
     */
    inline uintptr_t camera_node_get_forward_addr() {
        static const auto pattern = "0F 28 59 70 48 89";
        static auto addr    = FuncRelocation("camera_node_get_forward_addr", pattern, 0xf644470);
        return addr;
    }

    /*
     * hangs an object marker on the line from the game's camera to its target (MarkerTargets.cpp)
     */
    inline uintptr_t hang_marker_fn_addr() {
        static const auto pattern = "4C 8B DC 49 89 5B 18 56 48 81 EC 90 00 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 80 B9 9C 01 00 00 00 48 8B F2";
        static auto addr    = FuncRelocation("hang_marker_fn_addr", pattern, 0x2e92b20);
        return addr;
    }

    /*
     * where on the screen a place in the world is, 0 to 1 across and down (AimMiddle.cpp); the second
     * brings the place no farther than a distance from the camera first
     */
    inline uintptr_t screen_place_fn_addr() {
        static const auto pattern = "48 89 5C 24 08 57 48 83 EC 20 8B 41 64 4C 89 C3 48 89 D7 49 89 C9 83 F8 01 75 13 48 8B 0D ? ? ? ? 48 85 C9 74 07 E8 ? ? ? ? EB 15 83 F8 02 75 09 49 8B 81 C8 00 00 00 EB 07 48 8B 05 ? ? ? ? 48 85 C0 74 53 48 8D 88 10 03 00 00 49 89 D8 48 89 FA E8 ? ? ? ? F3 0F 10 03 F3 0F 10 15 ? ? ? ? F3 0F 58 C2";
        static auto addr    = FuncRelocation("screen_place_fn_addr", pattern, 0xf869600);
        return addr;
    }

    inline uintptr_t screen_place_near_fn_addr() {
        static const auto pattern = "48 89 6C 24 18 56 57 41 56 48 81 EC A0 00 00 00 44 0F 29 54 24 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 8B 41 64 49 8B E9 44 0F 28 D2 4C 8B F2 48 8B F9";
        static auto addr    = FuncRelocation("screen_place_near_fn_addr", pattern, 0x15d9e10);
        return addr;
    }

    /*
     * how far from the picture's middle a place in the world is, for what Ikaros is aimed at (AimMiddle.cpp)
     */
    inline uintptr_t from_the_middle_fn_addr() {
        static const auto pattern = "40 53 55 56 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 41 C7 00 FF FF 7F 7F 49 8B F0 48 8B 0D ? ? ? ? 4C 8D 44 24 20 48 8B EA E8 ? ? ? ? 0F 28 05 ? ? ? ? 0F B6 D8 0F 5C 44 24 20 66 0F 3A 40 C0 3F F3 0F 11 06";
        static auto addr    = FuncRelocation("from_the_middle_fn_addr", pattern, 0x2ba6aa0);
        return addr;
    }

    inline uintptr_t calc_ui_viewport_addr() {
        static const auto  pattern = "55 48 8D 6C 24 A9 48 81 EC E0 00 00 00 48 8B 05 ? ? ? ? 48 31 E0 48 89 45 2F";
        static auto addr    = FuncRelocation("calc_ui_viewport_addr", pattern, 0xbcdf9f0);
        return addr;
    }

    inline uintptr_t g_ui_viewport_addr() {
        static const auto pattern = "0F 11 05 ? ? ? ? E8 ? ? ? ? 48 8D 55 C7";
        static auto addr    = InstructionRelocation("g_ui_viewport_addr", pattern, 3, 7, 0x49e9898);
        return addr;
    }
}
