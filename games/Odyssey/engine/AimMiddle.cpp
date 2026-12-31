#include "AimMiddle.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <intrin.h>

#include <ModSettings.h>
#include <mods/VR.hpp>
#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

#include "memory/offsets.h"

namespace
{
    safetyhook::InlineHook s_screen_place{}, s_screen_place_near{};
    std::atomic<bool>      s_on{ true };
    uintptr_t              s_from_the_middle = 0; // the function that decides what Ikaros is aimed at

    void as_in_the_whole_picture(float* place)
    {
        static auto vr = VR::get();
        if (place == nullptr || !s_on.load(std::memory_order_relaxed) || !vr->is_hmd_active() || ModSettings::showFlatScreenDisplay()) {
            return;
        }
        const auto  fr = vr->get_runtime()->frustums[0]; // tangents: left, right, top, bottom
        const float up = fr[2], down = -fr[3];
        if (!(up > 0.05f) || !(down > 0.05f) || std::fabs(up - down) < 1.0e-3f) {
            return;
        }
        const float above = up - place[1] * (up + down); // the thing's height above straight ahead
        place[1] = 0.5f - above / (2.0f * std::max(up, down));
        static std::atomic<bool> s_said{ false };
        if (!s_said.exchange(true)) {
            spdlog::info("[Aim] the picture reaches up {:.3f} and down {:.3f}: what the game takes to be aimed at is counted from straight ahead, not from the picture's middle", up, down);
        }
    }

    bool on_screen_place(void* cameras, const float* world, float* place)
    {
        const bool in_view = s_screen_place.call<bool>(cameras, world, place);
        // Only for the comparison with the picture's middle, in the first part of that function. Its second
        // part compares with a cursor's place, and the game puts that cursor on a target with this same
        // function and turns the place back into a direction through the camera: those two need the true one.
        if ((uintptr_t)_ReturnAddress() - s_from_the_middle < 0x60) {
            as_in_the_whole_picture(place);
        }
        return in_view;
    }

    // (The same for a thing brought no farther than `distance` from the camera first.)
    bool on_screen_place_near(void* cameras, const float* world, float distance, float* place)
    {
        const bool in_view = s_screen_place_near.call<bool>(cameras, world, distance, place);
        as_in_the_whole_picture(place);
        return in_view;
    }
}

void AimMiddle::set_on(bool on)
{
    s_on = on;
}

void AimMiddle::InstallHooks()
{
    const auto one = memory::screen_place_fn_addr(), two = memory::screen_place_near_fn_addr();
    s_from_the_middle = memory::from_the_middle_fn_addr();
    if (one != 0 && two != 0 && s_from_the_middle != 0) { // (0: not found in this version of the game)
        s_screen_place      = safetyhook::create_inline((void*)one, (void*)&on_screen_place);
        s_screen_place_near = safetyhook::create_inline((void*)two, (void*)&on_screen_place_near);
    }
    if (!s_screen_place || !s_screen_place_near) {
        spdlog::error("[Aim] the game's functions that say where on the screen a thing is were not found: with the rows at the top left out, Ikaros aims below the dot");
    }
}
