// (tests\win\visual_switches.py) RX_VK_INVARIANT / RX_VK_NO_INVARIANT: the choice vk_coopmat.cpp coopmat_init() makes from
// the card's vendor id and the two variables' values (Shader::Backend::SPIRV::position_invariant_wanted, mma_layout.h).
#include <cstdio>

#include "shader_recompiler/backend/spirv/mma_layout.h"

static int fails;

static void check(const char* what, bool got, bool want) {
    std::printf("  %-4s %s: %s\n", got == want ? "ok" : "FAIL", what, got ? "on" : "off");
    if (got != want) fails++;
}

int main() {
    using Shader::Backend::SPIRV::position_invariant_wanted;
    const unsigned nvidia = 0x10DE, amd = 0x1002, intel = 0x8086;
    check("NVIDIA, nothing set (as before)", position_invariant_wanted(nvidia, nullptr, nullptr), false);
    check("NVIDIA, RX_VK_INVARIANT=1", position_invariant_wanted(nvidia, "1", nullptr), true);
    check("NVIDIA, RX_VK_INVARIANT=0", position_invariant_wanted(nvidia, "0", nullptr), false);
    check("NVIDIA, RX_VK_INVARIANT= (empty)", position_invariant_wanted(nvidia, "", nullptr), false);
    check("NVIDIA, RX_VK_INVARIANT=1 and RX_VK_NO_INVARIANT=1", position_invariant_wanted(nvidia, "1", "1"), false);
    check("AMD, nothing set (as before)", position_invariant_wanted(amd, nullptr, nullptr), true);
    check("Intel, nothing set (as before)", position_invariant_wanted(intel, nullptr, nullptr), true);
    check("AMD, RX_VK_INVARIANT=0 (on regardless, as before)", position_invariant_wanted(amd, "0", nullptr), true);
    check("AMD, RX_VK_NO_INVARIANT=1 (as before)", position_invariant_wanted(amd, nullptr, "1"), false);
    check("AMD, RX_VK_NO_INVARIANT= (set, empty: off, as before)", position_invariant_wanted(amd, nullptr, ""), false);
    std::printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
