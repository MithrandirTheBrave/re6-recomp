// Resident Evil 6: the picture in the screen's shape (fullscreen without black bars), as gu-native does for MHGU.
//
// Layer 1, the render size. The renderer's device setup (main+0x1648650) keeps a table of two screen sizes, docked and
// handheld, filled from the sizes its caller passes (main+0x34e214..0x34e23c build 1920x1080 and 1280x720 on the stack
// for the call at main+0x34e288), or from its own constants when none come (main+0x1648e44..0x1648e90). Every render
// target and the window's textures come from that size, so these instructions get a size of the screen's shape: as
// wide as before and taller on a screen narrower than 16:9 (16:10: 1280x800, 1920x1200), as tall and wider on a wider
// one (20:9: 1600x720, 2400x1080). Shapes from 5:4 to 21:9. The presenter then fills the screen
// (present_image.cpp g_picture_aspect).
//
// Layer 2, the cameras. The renderer's viewport loop (main+0x1600d68) gives each viewport's camera the viewport's
// width / height as its aspect (camera +0x50: uCamera's mAspect, main+0x124b4d8), and the viewports stay in the
// console's 1280x720 coordinates: 16:9 whatever the render size, a stretched picture. Its fdiv (main+0x1600d80) now
// jumps to a few instructions of ours next to main: the same division, and an aspect of exactly 16:9 (a screen's
// camera) becomes the picture's; other shapes (render-to-texture cameras) stay. The comparison is exact: the
// division is correctly rounded, so any w / h equal to 16 / 9 gives the same float.
//
// Layer 3: see patch_cinema_viewport.
//
// Patched once, from nnsdk_attach (before the game's thread starts), after checking every instruction: another build
// of main is left alone. Only with <data>/aspect_fit at start (the settings menu's Aspect ratio > Fullscreen fit).

#include <android/native_window.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "nnsdk/host.h"
#include "nnsdk/re6_version.h"
#include "nnsdk/runtime.h"
#include "nnsdk/nvn/flags.h"

namespace nvn {
extern float g_picture_aspect;  // present_image.cpp
}

namespace nnsdk {
// The frame rate the game may go up to (the settings menu's FPS limit above 60; 0: the game's own MaxFps). Set by the
// presenter every frame (nvn/window.cpp), read by the game through patch_max_fps.
float g_re6_max_fps = 0.0f;

namespace {

uint32_t movz_w(int rd, uint32_t imm) { return 0x52800000u | (imm & 0xffff) << 5 | uint32_t(rd); }
uint32_t movz_x(int rd, uint32_t imm) { return 0xd2800000u | (imm & 0xffff) << 5 | uint32_t(rd); }
uint32_t movk_x_lsl32(int rd, uint32_t imm) { return 0xf2c00000u | (imm & 0xffff) << 5 | uint32_t(rd); }

struct Patch {
    uint32_t offset, expected, value;
};

bool write_code(uint8_t* main, const Patch* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint32_t w;
        memcpy(&w, main + p[i].offset, 4);
        if (w != p[i].expected) {
            printf("[re6] main+%#x is %08x, not %08x: another build, no fullscreen\n", p[i].offset, w, p[i].expected);
            return false;
        }
    }
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    for (size_t i = 0; i < n; i++) {
        uint8_t* a = main + p[i].offset;
        const uintptr_t first = reinterpret_cast<uintptr_t>(a) & ~(page - 1);
        if (mprotect(reinterpret_cast<void*>(first), page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return false;
        memcpy(a, &p[i].value, 4);
        mprotect(reinterpret_cast<void*>(first), page, PROT_READ | PROT_EXEC);
        __builtin___clear_cache(reinterpret_cast<char*>(a), reinterpret_cast<char*>(a + 4));
    }
    return true;
}

// The size for one of the game's sizes: the same width (narrower screen) or height (wider), even numbers.
void fit(uint32_t w, uint32_t h, float aspect, uint32_t* ow, uint32_t* oh) {
    const float base = float(w) / float(h);
    if (aspect < base) {
        *ow = w;
        *oh = uint32_t(std::lround(w / aspect / 2.0f)) * 2;
    } else {
        *ow = uint32_t(std::lround(h * aspect / 2.0f)) * 2;
        *oh = h;
    }
}

// Executable memory within a branch's reach (+-128 MB) of `site`, 256 bytes for one patch's few instructions: from a
// page near main, shared by the patches (they're written once, at start, before the game's threads), a new page when
// the last one is full or out of reach. Above main's end or below its start, wherever the address space is free.
// Writable until seal().
uint32_t* code_near(const NnsdkHost& host, uintptr_t site) {
    static uint8_t* pool = nullptr;
    static size_t used = 0;
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    const auto reach = [&](uintptr_t p) {
        const intptr_t d = intptr_t(p) - intptr_t(site);
        return d > -(intptr_t(1) << 27) + 4096 && d < (intptr_t(1) << 27) - 4096;
    };
    if (pool && used + 256 <= page && reach(reinterpret_cast<uintptr_t>(pool + used))) {
        if (mprotect(pool, page, PROT_READ | PROT_WRITE) != 0) return nullptr;
        uint32_t* t = reinterpret_cast<uint32_t*>(pool + used);
        used += 256;
        return t;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(host.main_base) & ~(page - 1);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(host.main_base) + host.main_size + page - 1) & ~(page - 1);
    for (uintptr_t step = 1u << 20; step < (100u << 20); step += 1u << 20) {
        for (const uintptr_t hint : {end + step, start - step}) {
            void* p = mmap(reinterpret_cast<void*>(hint), page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) continue;
            if (reach(reinterpret_cast<uintptr_t>(p))) {
                pool = static_cast<uint8_t*>(p);
                used = 256;
                return static_cast<uint32_t*>(p);
            }
            munmap(p, page);
        }
    }
    return nullptr;
}

// The page of a patch's instructions back to read + execute, and the instruction cache told
bool seal(uint32_t* t, size_t words) {
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    void* first = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(t) & ~(page - 1));
    if (mprotect(first, page, PROT_READ | PROT_EXEC) != 0) return false;
    __builtin___clear_cache(reinterpret_cast<char*>(t), reinterpret_cast<char*>(t + words));
    return true;
}

uint32_t branch(uintptr_t from, uintptr_t to) { return 0x14000000u | (uint32_t((intptr_t(to) - intptr_t(from)) >> 2) & 0x3ffffff); }
uint32_t ldr_s_literal(int rt, uintptr_t from, uintptr_t literal) {
    return 0x1c000000u | (uint32_t((intptr_t(literal) - intptr_t(from)) >> 2) & 0x7ffff) << 5 | uint32_t(rt);
}

// Layer 2: the viewport loop's aspect (see the top). Returns false (and changes nothing) if it can't.
bool patch_camera_aspect(const NnsdkHost& host, const Re6Version& ver, float aspect) {
    auto* main = const_cast<uint8_t*>(host.main_base);
    const uint32_t kSite = ver.camera_aspect;
    constexpr uint32_t kFdiv = 0x1e211800, kStore = 0xbd0052e0;  // fdiv s0, s0, s1; str s0, [x23, #0x50]
    uint32_t w0, w1;
    memcpy(&w0, main + kSite, 4);
    memcpy(&w1, main + kSite + 4, 4);
    if (w0 != kFdiv || w1 != kStore) {
        printf("[re6] main+%#x is %08x %08x: no camera patch\n", kSite, w0, w1);
        return false;
    }
    const uintptr_t site = reinterpret_cast<uintptr_t>(main) + kSite;
    uint32_t* t = code_near(host, site);
    if (!t) {
        printf("[re6] no memory near main for the camera patch\n");
        return false;
    }
    const auto at = [&](int i) { return reinterpret_cast<uintptr_t>(t + i); };
    const float sixteen_nine = 16.0f / 9.0f;
    t[0] = kFdiv;                                   // fdiv s0, s0, s1        (the game's)
    t[1] = ldr_s_literal(1, at(1), at(8));          // ldr  s1, =16/9
    t[2] = 0x1e212000;                              // fcmp s0, s1
    t[3] = 0x54000041;                              // b.ne t+5
    t[4] = ldr_s_literal(0, at(4), at(9));          // ldr  s0, =picture aspect
    t[5] = kStore;                                  // str  s0, [x23, #0x50]  (the game's)
    t[6] = branch(at(6), site + 8);                 // back after the store
    t[7] = 0xd503201f;                              // nop
    memcpy(&t[8], &sixteen_nine, 4);
    memcpy(&t[9], &aspect, 4);
    if (!seal(t, 10)) return false;
    const Patch jump{kSite, kFdiv, branch(site, at(0))};
    return write_code(main, &jump, 1);
}

// Layer 3, the cutscenes' viewport. sRender (main+0x332230) keeps the screen's 16:9 part, centred, at +0xdb0 (left,
// top, right, bottom: on a 1280x802 picture 0,41 - 1280,761). For a cutscene's wide picture it takes that part's width
// and height times two constants (0.122, 0.878 of the height: 88 to 632 of 720) as the viewport, from 0, not from the
// part's corner: on 16:10 the bottom black band was twice the top one. And the HUD (the subtitles too) is drawn over
// the whole picture, its 720 stretched to 802: those numbers are scaled the same way here, so the subtitles stay above
// the bottom band as on the console. After the last of them (main+0x33257c) a few instructions of ours scale the
// viewport by the whole picture over that part (802 / 720 on 16:10; the width on a wider screen): 98 to 704, the
// bands equal, the subtitles inside.
bool patch_cinema_viewport(const NnsdkHost& host, const Re6Version& ver) {
    auto* main = const_cast<uint8_t*>(host.main_base);
    const uint32_t kSite = ver.cinema_viewport;
    constexpr uint32_t kFcvt = 0x1e38001b;   // fcvtzs w27, s0 (the bottom; w24 left, w25 right, w26 top)
    const uint32_t kRenderSlot = ver.render;  // sRender's pointer (the code before reads it the same way)
    uint32_t w;
    memcpy(&w, main + kSite, 4);
    if (w != kFcvt) {
        printf("[re6] main+%#x is %08x: no cutscene viewport patch\n", kSite, w);
        return false;
    }
    const uintptr_t site = reinterpret_cast<uintptr_t>(main) + kSite;
    uint32_t* t = code_near(host, site);
    if (!t) return false;
    const auto at = [&](int i) { return reinterpret_cast<uintptr_t>(t + i); };
    t[0] = kFcvt;                                                   // fcvtzs w27, s0        (the game's)
    t[1] = 0x58000000u | uint32_t((at(22) - at(1)) >> 2) << 5 | 9;  // ldr x9, =&sRender     (x9..x12: set before use)
    t[2] = 0xf9400129;                                              // ldr x9, [x9]
    t[3] = 0xb94db52a;                                              // ldr w10, [x9, #0xdb4] (the 16:9 part's top
    t[4] = 0xb94dbd2b;                                              // ldr w11, [x9, #0xdbc]  and bottom)
    t[5] = 0x0b0b014c;                                              // add w12, w10, w11     (the picture's height)
    t[6] = 0x4b0a016b;                                              // sub w11, w11, w10     (the part's)
    t[7] = 0x340000ab;                                              // cbz w11, t+12
    t[8] = 0x1b0c7f5a;                                              // mul w26, w26, w12
    t[9] = 0x1acb0f5a;                                              // sdiv w26, w26, w11    (top)
    t[10] = 0x1b0c7f7b;                                             // mul w27, w27, w12
    t[11] = 0x1acb0f7b;                                             // sdiv w27, w27, w11    (bottom)
    t[12] = 0xb94db12a;                                             // ldr w10, [x9, #0xdb0] (left
    t[13] = 0xb94db92b;                                             // ldr w11, [x9, #0xdb8]  and right)
    t[14] = 0x0b0b014c;                                             // add w12, w10, w11
    t[15] = 0x4b0a016b;                                             // sub w11, w11, w10
    t[16] = 0x340000ab;                                             // cbz w11, t+21
    t[17] = 0x1b0c7f18;                                             // mul w24, w24, w12
    t[18] = 0x1acb0f18;                                             // sdiv w24, w24, w11
    t[19] = 0x1b0c7f39;                                             // mul w25, w25, w12
    t[20] = 0x1acb0f39;                                             // sdiv w25, w25, w11    (no flags touched:
    t[21] = branch(at(21), site + 4);                               // back                   the b.eq after uses them)
    const uint64_t slot = reinterpret_cast<uint64_t>(main + kRenderSlot);
    memcpy(&t[22], &slot, 8);
    if (!seal(t, 24)) return false;
    const Patch jump{kSite, kFcvt, branch(site, at(0))};
    return write_code(main, &jump, 1);
}

// Frame rates above 60. sMain's frame limiter (main+0x1626330; its fields from its properties, main+0x16256d4: mFps
// +0x48, mMaxFps +0x4c, mDeltaTime +0x78) measures each frame's step as elapsed time x mFps and waits until the step
// reaches mFps / mMaxFps: mMaxFps 60 is the cap, and the game's speed doesn't depend on it. Its load of mMaxFps jumps to
// a few instructions of ours that use g_re6_max_fps instead when it's above 0.
bool patch_max_fps(const NnsdkHost& host, const Re6Version& ver) {
    auto* main = const_cast<uint8_t*>(host.main_base);
    const uint32_t kSite = ver.max_fps;
    constexpr uint32_t kLoad = 0xbd404e61;  // ldr s1, [x19, #0x4c]
    uint32_t w;
    memcpy(&w, main + kSite, 4);
    if (w != kLoad) {
        printf("[re6] main+%#x is %08x: no frame rates above 60\n", kSite, w);
        return false;
    }
    const uintptr_t site = reinterpret_cast<uintptr_t>(main) + kSite;
    uint32_t* t = code_near(host, site);
    if (!t) return false;
    const auto at = [&](int i) { return reinterpret_cast<uintptr_t>(t + i); };
    t[0] = kLoad;                                                       // ldr  s1, [x19, #0x4c]  (the game's)
    t[1] = 0x58000000u | uint32_t((at(8) - at(1)) >> 2) << 5 | 8;       // ldr  x8, =&g_re6_max_fps (x8: set next)
    t[2] = 0xbd400102;                                                  // ldr  s2, [x8]          (s2: set before use)
    t[3] = 0x1e202048;                                                  // fcmp s2, #0.0
    t[4] = 0x5400004d;                                                  // b.le t+6
    t[5] = 0x1e204041;                                                  // fmov s1, s2
    t[6] = branch(at(6), site + 4);                                     // back
    t[7] = 0xd503201f;                                                  // nop
    const uint64_t address = reinterpret_cast<uint64_t>(&g_re6_max_fps);
    memcpy(&t[8], &address, 8);
    if (!seal(t, 10)) return false;
    const Patch jump{kSite, kLoad, branch(site, at(0))};
    return write_code(main, &jump, 1);
}

// A fix of the game's (always on): sSound's loader thread reads a stream's next block through a callback the stream
// keeps (+0x5a0, set by the read's start, 1.0.2 main+0x1683dc0, with the file read and the Opus packet sizes between)
// while another thread may stop the stream at any time, which clears it (main+0x1687810: +0x5a0, the block sizes...).
// The caller checks that the stream is still there before each block (+0x8, +0x10), but not this: on the console the
// three sSound threads share a core and that window is rarely hit; here they run side by side, and a zombie's grab
// (sounds switching while the SD was busy saving the pipeline cache) crashed it, calling 0 (2026-12-01, pc 0, lr
// main+0x1685768, thread sSound::LoadThr). Now a cleared callback, before the call or after it (the stream stopped
// while reading), makes the read fail as a read past the end does: nothing read, 0 returned (the outputs were zeroed
// at its start), and the caller's own checks end the stream.
bool patch_sound_read(const NnsdkHost& host, const Re6Version& ver) {
    auto* main = const_cast<uint8_t*>(host.main_base);
    const uint32_t kSite = ver.sound_read, kReturn = kSite + 0x288;
    constexpr uint32_t kBlr = 0xd63f0100, kEpilogue = 0xa9497bfd;  // blr x8; ldp x29, x30, [sp, #0x90]
    uint32_t w0, w1;
    memcpy(&w0, main + kSite, 4);
    memcpy(&w1, main + kReturn, 4);
    if (w0 != kBlr || w1 != kEpilogue) {
        printf("[re6] main+%#x is %08x, main+%#x %08x: no sound read guard\n", kSite, w0, kReturn, w1);
        return false;
    }
    const uintptr_t site = reinterpret_cast<uintptr_t>(main) + kSite;
    uint32_t* t = code_near(host, site);
    if (!t) return false;
    const auto at = [&](int i) { return reinterpret_cast<uintptr_t>(t + i); };
    t[0] = 0xb40000a8;                                   // cbz  x8, 5           (no callback: fail)
    t[1] = kBlr;                                         // blr  x8              (the game's)
    t[2] = 0xf942d288;                                   // ldr  x8, [x20, #0x5a0]
    t[3] = 0xb4000048;                                   // cbz  x8, 5           (stopped while reading: fail)
    t[4] = branch(at(4), site + 4);                      // b    back
    t[5] = 0x2a1f03e0;                                   // mov  w0, wzr
    t[6] = branch(at(6), reinterpret_cast<uintptr_t>(main) + kReturn);  // b the return
    if (!seal(t, 7)) return false;
    const Patch jump{kSite, kBlr, branch(site, at(0))};
    return write_code(main, &jump, 1);
}

}  // namespace

// For the other patches (re6_cheats.cpp): instructions of ours within a branch of site, writable until sealed
uint32_t* re6_code_near(const NnsdkHost& host, uintptr_t site) { return code_near(host, site); }
bool re6_code_seal(uint32_t* t, size_t words) { return seal(t, words); }

void apply_re6_display(const NnsdkHost& host) {
    const Re6Version* ver = re6_version(host);
    if (!ver) return;
    printf("[re6] game version %s\n", ver->name);
    printf("[re6] sound stream read guard: %s\n", patch_sound_read(host, *ver) ? "on" : "off");
    printf("[re6] frame rates above 60: %s\n", patch_max_fps(host, *ver) ? "yes (the FPS limit sets the game's MaxFps)" : "no");
    // Base resolution in handheld mode (the settings menu, read at start): 720p is the game's; 540p for weak phones; 900p or 1080p without
    // docked mode (the window's textures are already docked-sized, 1920x1080).
    uint32_t bw = 1280, bh = 720;
    if (NVN_FLAG("resolution_1080")) bw = 1920, bh = 1080;
    else if (NVN_FLAG("resolution_900")) bw = 1600, bh = 900;
    else if (NVN_FLAG("resolution_540")) bw = 960, bh = 540;  // weak phones (the HUD is drawn at it too: softer text)
    else if (NVN_FLAG("resolution_360")) bw = 640, bh = 360;  // the weakest (Low-end mode's Toaster: frame rate over looks)
    // Fullscreen fit: both sizes in the screen's shape, and the cameras with them.
    float aspect = 16.0f / 9.0f, screen = aspect;
    int32_t sw = 0, sh = 0;
    bool fit_screen = false;
    if (NVN_FLAG("aspect_fit")) {
        auto* window = static_cast<ANativeWindow*>(host.native_window);
        sw = window ? ANativeWindow_getWidth(window) : 0, sh = window ? ANativeWindow_getHeight(window) : 0;
        if (sw > 0 && sh > 0) {
            screen = float(std::max(sw, sh)) / float(std::min(sw, sh));
            aspect = std::clamp(screen, 5.0f / 4.0f, 21.0f / 9.0f);
            fit_screen = std::fabs(aspect - 16.0f / 9.0f) >= 0.01f;
            if (!fit_screen) printf("[re6] the screen is 16:9 (%dx%d): its shape is the game's\n", sw, sh);
        } else {
            printf("[re6] no window size yet: 16:9\n");
        }
    } else {
        printf("[re6] the console's 16:9 picture (Fullscreen fit is off)\n");
    }
    uint32_t dw = 1920, dh = 1080, hw = bw, hh = bh;
    if (fit_screen) {
        fit(1920, 1080, aspect, &dw, &dh);
        fit(bw, bh, aspect, &hw, &hh);
    }
    if (!fit_screen && bw == 1280) {
        printf("[re6] the game's own sizes: 1920x1080 docked, 1280x720 handheld\n");
        return;
    }
    auto* main = const_cast<uint8_t*>(host.main_base);
    const Patch patches[] = {
        {ver->default_sizes[0], 0x5280a01a, movz_w(26, hw)},        // mov w26, #1280 (no size given)
        {ver->default_sizes[1], 0x52805a19, movz_w(25, hh)},        // mov w25, #720
        {ver->default_sizes[2], 0xb2190fea, movz_x(10, dw)},        // mov x10, #0x78000000780 (docked: 1920 ...)
        {ver->default_sizes[3], 0xf2c0870a, movk_x_lsl32(10, dh)},  // movk x10, #0x438, lsl #32 (... x 1080)
        {ver->default_sizes[4], 0x5280a00b, movz_w(11, hw)},        // mov w11, #1280 (handheld)
        {ver->default_sizes[5], 0x52805a0b, movz_w(11, hh)},        // mov w11, #720
        // The sizes the game really uses: its renderer is created at main+0x34e288 with both sizes on the stack (the
        // table above is only the fallback when no sizes are given)
        {ver->renderer_sizes[0], 0xd280a00a, movz_x(10, hw)},        // mov x10, #1280         (handheld ...)
        {ver->renderer_sizes[1], 0xf2c05a0a, movk_x_lsl32(10, hh)},  // movk x10, #0x2d0, lsl #32 (... x 720)
        {ver->renderer_sizes[2], 0xb2190fe8, movz_x(8, dw)},         // mov x8, #0x78000000780 (docked: 1920 ...)
        {ver->renderer_sizes[3], 0xf2c08708, movk_x_lsl32(8, dh)},   // movk x8, #0x438, lsl #32 (... x 1080)
    };
    if (!write_code(main, patches, sizeof patches / sizeof patches[0])) return;
    bool camera = false;
    if (fit_screen) {
        nvn::g_picture_aspect = float(hw) / float(hh);
        camera = patch_camera_aspect(host, *ver, float(hw) / float(hh));
        printf("[re6] cutscenes centred: %s\n", patch_cinema_viewport(host, *ver) ? "yes" : "no");
    }
    printf("[re6] sizes: docked %ux%u, handheld %ux%u (base %up)%s\n", dw, dh, hw, hh, bh,
           fit_screen ? (camera ? ", fullscreen fit with the cameras at the picture's shape"
                               : ", fullscreen fit but the cameras at 16:9 (stretched)")
                      : "");
    if (fit_screen) printf("[re6] screen %dx%d (%.3f)\n", sw, sh, screen);
}

// (debug: with log_viewports in mhr.ini, every 2 s, sRender's viewports: the eight entries (+0x40 + 0x1a0 k: +0x48
// camera, +0x60 on, +0x63 kind, +0x68 rect) and its rects at +0xd40, +0xd50, +0xdb0)
void re6_debug_render_dump() {
    if (!NVN_FLAG("log_viewports")) return;
    static int frame = 0;
    if (++frame % 120) return;
    const NnsdkHost& h = host();
    const Re6Version* ver = re6_version(h);
    if (!ver) return;
    const uint8_t* r = *reinterpret_cast<uint8_t* const*>(h.main_base + ver->render);
    if (!r) return;
    const auto rect = [&](uint32_t o) {
        const int32_t* v = reinterpret_cast<const int32_t*>(r + o);
        printf(" +%#x %d,%d-%d,%d", o, v[0], v[1], v[2], v[3]);
    };
    printf("[render]");
    rect(0xd40);
    rect(0xd50);
    rect(0xdb0);
    if (const uint8_t* pr = *reinterpret_cast<uint8_t* const*>(h.main_base + ver->primitive)) {
        const int32_t* v = reinterpret_cast<const int32_t*>(pr + 0x30);
        printf(" | sPrimitive layout %d virtual %dx%d", v[0], v[1], v[2]);
    }
    printf("\n");
    for (int k = 0; k < 8; k++) {
        const uint8_t* e = r + 0x40 + 0x1a0 * k;
        const int32_t* v = reinterpret_cast<const int32_t*>(e + 0x28);
        const void* cam = *reinterpret_cast<void* const*>(e + 0x8);
        printf("[render] vp%d on %u kind %u rect %d,%d-%d,%d cam %p aspect %.3f\n", k, e[0x20], e[0x23], v[0], v[1], v[2],
               v[3], cam, cam ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(cam) + 0x50) : 0.0f);
    }
    fflush(stdout);
}

}  // namespace nnsdk
