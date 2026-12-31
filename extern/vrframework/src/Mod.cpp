#include "Mod.hpp"

// PORT FROM: REFramework/src/Mod.hpp (ModKey methods were inline there; moved to a TU).

namespace {
    // What a key is called, for the menu ("F12", "Num -"); its number if Windows has no name for it.
    std::string key_name(int32_t key) {
        UINT scan = MapVirtualKeyA((UINT)key, MAPVK_VK_TO_VSC);
        switch (key) {
        case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
        case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
            scan |= 0x100; // (the keys that share a scan code with the number pad's)
            break;
        default:
            break;
        }
        char text[64]{};
        if (scan != 0 && GetKeyNameTextA((LONG)(scan << 16), text, (int)sizeof(text)) > 0) {
            return text;
        }
        return std::to_string(key);
    }
}

bool ModKey::draw(std::string_view name) {
    if (name.empty()) return false;
    ImGui::PushID(this);
    ImGui::Button(name.data());
    if (ImGui::IsItemHovered() && ImGui::GetIO().MouseDown[0]) m_waiting_for_new_key = true;

    if (m_waiting_for_new_key) {
        const auto& keys = g_framework->get_keyboard_state();
        for (int32_t k = 0; k < (int32_t)keys.size(); ++k) {
            if (k == VK_LBUTTON || k == VK_RBUTTON) continue;
            if (keys[k]) {
                const bool erase = (k == VK_ESCAPE || k == VK_BACK);
                m_value = erase ? UNBOUND_KEY : k;
                m_waiting_for_new_key = false;
                break;
            }
        }
        ImGui::SameLine();
        ImGui::Text("Press any key...");
    } else {
        ImGui::SameLine();
        if (m_value >= 0 && m_value <= 255) ImGui::Text("%s", key_name(m_value).c_str());
        else ImGui::Text("Not bound");
    }
    ImGui::PopID();
    return true;
}

bool ModKey::is_key_down() const {
    if (m_value < 0 || m_value > 255) return false;
    if (m_value == VK_LBUTTON || m_value == VK_RBUTTON) return false;
    return g_framework->get_keyboard_state()[(uint8_t)m_value] != 0;
}

bool ModKey::is_key_down_once() {
    const auto down = is_key_down();
    if (!m_was_key_down && down) { m_was_key_down = true; return true; }
    if (!down) m_was_key_down = false;
    return false;
}
