#include "mods/VRConfig.hpp"

std::shared_ptr<VRConfig>& VRConfig::get() {
    static auto instance = std::make_shared<VRConfig>();
    return instance;
}
