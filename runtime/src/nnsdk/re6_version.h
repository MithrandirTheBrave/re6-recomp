// Resident Evil 6: the game's addresses the port uses, for each version of main it knows: the base game 1.0.0 and its
// 1.0.2 update (the last one). Picked by main's build ID; a main not listed here gets none of the RE6 extras (display
// patches, aim assist, cheats) and runs as it is.
//
// The 1.0.2 column was found from the 1.0.0 one (2026-11-28, tools in the scratchpad: map102.py): each code site's
// instructions, with the address-dependent ones masked, matched exactly one place in 1.0.2's main, with the patched
// instruction the same; each global was read back from the 1.0.2 code that matches 1.0.0 code loading it. Code moved
// by +0x3f0 to +0x2d20, the globals all by +0x4110; the objects' field offsets didn't change.
#pragma once

#include <cstdint>
#include <cstring>

#include "nnsdk/host.h"

namespace nnsdk {

struct Re6Version {
    const char* name;
    uint8_t build_id[8];
    // re6_display.cpp: the code sites it patches
    uint32_t camera_aspect;      // fdiv s0, s0, s1 (the viewport loop's aspect)
    uint32_t cinema_viewport;    // fcvtzs w27, s0 (the cutscene viewport's bottom)
    uint32_t max_fps;            // ldr s1, [x19, #0x4c] (the frame loop's mMaxFps)
    uint32_t default_sizes[6];   // the fallback size table: mov w26 / mov w25 / mov x10 / movk x10 / mov w11 / mov w11
    uint32_t renderer_sizes[4];  // the renderer's sizes: mov x10 / movk x10 (handheld), mov x8 / movk x8 (docked)
    // Globals: the instance pointers and sUnit's DTI
    uint32_t render;     // sRender (sCamera's viewports are in it)
    uint32_t primitive;  // sPrimitive
    uint32_t unit;       // sUnit
    uint32_t unit_dti;   // sUnit's DTI
    uint32_t game_man;   // sGameMan (re6_cheats.cpp: Extra Content's clock is in it)
    // re6_cheats.cpp: the one-instruction patches
    uint32_t rapid_fire, no_grab, one_hit;
    // re6_display.cpp: the sound streams' read callback (blr x8 in the loader thread's read; its return 0x288 on)
    uint32_t sound_read;
};

inline constexpr Re6Version kRe6Versions[] = {
    {"1.0.0", {0x2a, 0x79, 0x7a, 0x89, 0x5c, 0x35, 0x38, 0x3b},
     0x1600d80, 0x33257c, 0x1626330,
     {0x1648e44, 0x1648e48, 0x1648e70, 0x1648e74, 0x1648e88, 0x1648e90},
     {0x34e214, 0x34e23c, 0x34e21c, 0x34e220},
     0x2a5af08, 0x2a5bac0, 0x2a5c670, 0x2a5c638, 0x28e5a00,
     0x1097134, 0x101f004, 0x970cc8,
     0x1682a44},
    {"1.0.2", {0x06, 0x1d, 0x2a, 0x06, 0xcd, 0x70, 0x07, 0x85},
     0x16039c0, 0x33296c, 0x1628f70,
     {0x164bb64, 0x164bb68, 0x164bb90, 0x164bb94, 0x164bba8, 0x164bbb0},
     {0x34e604, 0x34e62c, 0x34e60c, 0x34e610},
     0x2a5f018, 0x2a5fbd0, 0x2a60780, 0x2a60748, 0x28e9b10,
     0x1099d54, 0x1021be4, 0x972808,
     0x1685764},
};

// This main's column, or null for a main the port doesn't know.
inline const Re6Version* re6_version(const NnsdkHost& host) {
    if (!host.main_base) return nullptr;
    for (const Re6Version& v : kRe6Versions)
        if (memcmp(host.main_build_id, v.build_id, sizeof v.build_id) == 0) return &v;
    return nullptr;
}

}  // namespace nnsdk
