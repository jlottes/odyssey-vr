#pragma once

// Kept for source compatibility with the anvil ports, which register VRConfig::get() first in
// Mods::Mods(). All VR options now live in the VR mod's section of the menu.

#include <memory>
#include "Mod.hpp"

class VRConfig : public Mod {
public:
    static std::shared_ptr<VRConfig>& get();
    std::string_view get_name() const override { return "VR_Config"; }
};
