// Resident Evil 6: aim assist (re6_aim_sticks, below), and the read-only probe it was found with (DEBUG).
//
// The probe: with <data>/aim_probe present, once a second it writes to log.txt what an aim assist would work from: the units on
// sUnit's move lines that are enemies (a class under uEnemy) or the player (under uPlayer), and the screen's camera.
// It only reads game memory (through process_vm_readv, so a stale pointer reads as nothing instead of a crash) and
// never writes it or the input.
//
// What it relies on (Switch 1.0.0, main's build ID 2a797a895c35383b), from main's code:
// - MtDTI, the engine's class descriptors: +0x08 name, +0x10 next sibling, +0x18 first child, +0x20 parent. Every
//   MtObject's vtable slot 5 (+0x28) is getDTI(), "adrp x0; add x0; ret" -- decoded here instead of called.
// - sUnit: its DTI at main+0x2a5c638 and the instance pointer right after (main+0x2a5c670, cleared by ~sUnit at
//   main+0x360014). Its move lines (sUnit vtable slot 15, main+0x16af050): count u32 at +0xe50; line i at
//   +0x260 + 0x30*i: u32 flags, +0x268 the first cUnit. cUnit: +0x14 u32 flags (& 0x407 == 0x402: moving),
//   +0x20 the next unit, +0x38 u64 line mask.
// - sCamera: instance at main+0x2a5af08 (sCamera's DTI is main+0x2a5aed0); viewport k at +0x40 + 0x1a0*k with the
//   uCamera at +0x08 and "on" at +0x20 from there (see re6_debug_render_dump in re6_display.cpp).

#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/re6_version.h"
#include "nnsdk/runtime.h"

namespace nnsdk {
namespace {

// (this version's: re6_version.h; the main+ addresses in these comments are 1.0.0's)
uint64_t kUnitInstance = 0, kCameraInstance = 0, kUnitDti = 0;

uint64_t g_main = 0, g_main_end = 0, g_text_end = 0;
constexpr float kPiF = 3.14159265f;

// A read that fails (bad pointer) instead of crashing.
bool peek(uint64_t addr, void* out, size_t n) {
    if (addr < 0x10000) return false;
    iovec local{out, n}, remote{reinterpret_cast<void*>(addr), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
template <class T> T rd(uint64_t addr, T fallback = T{}) {
    T v;
    return peek(addr, &v, sizeof v) ? v : fallback;
}

bool in_main(uint64_t a) { return a >= g_main && a < g_main_end; }

// The object's class: decode its getDTI() (vtable slot 5).
uint64_t dti_of_vt(uint64_t vt) {
    if (!in_main(vt)) return 0;
    const uint64_t fn = rd<uint64_t>(vt + 0x28);
    if (fn < g_main || fn >= g_text_end) return 0;
    uint32_t code[3];
    if (!peek(fn, code, sizeof code)) return 0;
    if ((code[0] & 0x9f00001f) != 0x90000000 || (code[1] & 0xffc003ff) != 0x91000000 || code[2] != 0xd65f03c0)
        return 0;
    int64_t imm = (code[0] >> 29 & 3) | int64_t(code[0] >> 5 & 0x7ffff) << 2;
    if (imm & (1 << 20)) imm -= 1 << 21;
    return ((fn & ~0xfffull) + (imm << 12)) + (code[1] >> 10 & 0xfff);
}
uint64_t dti_of(uint64_t obj) { return dti_of_vt(rd<uint64_t>(obj)); }

std::string dti_name(uint64_t dti) {
    char b[64] = {};
    const uint64_t s = rd<uint64_t>(dti + 8);
    if (!in_main(s)) return "?";
    peek(s, b, sizeof b - 1);
    return b;
}

// Is dti `base` or a class under it?
bool is_a(uint64_t dti, uint64_t base) {
    for (int i = 0; dti && i < 32; ++i, dti = rd<uint64_t>(dti + 0x20))
        if (dti == base) return true;
    return false;
}

// Finds a class's DTI by name in the whole tree (from the root above sUnit's).
uint64_t find_dti(uint64_t root, const char* name, int depth = 0) {
    for (uint64_t c = rd<uint64_t>(root + 0x18); c && depth < 40; c = rd<uint64_t>(c + 0x10)) {
        if (dti_name(c) == name) return c;
        if (uint64_t f = find_dti(c, name, depth + 1)) return f;
    }
    return 0;
}

// Step 2 of the probe: where the game keeps the aim's angles. Ten times a second, the camera's direction (from its
// position +0x60 and look point +0x80) as yaw = atan2(x, z) and pitch = asin(y); then every float in the camera, the
// objects it points to and the two players is compared with yaw, -yaw, yaw + pi, -yaw + pi, pitch and -pitch (radians,
// yaw wrapped to +-pi). Counted only while the view is turning, separately with and without ZL held; every 10 s the
// places that kept matching are logged ("[aim] angle ...").
struct Region {
    char tag[24];
    uint64_t addr;
    uint32_t size;
};

float wrap(float a) {
    while (a > kPiF) a -= 2 * kPiF;
    while (a < -kPiF) a += 2 * kPiF;
    return a;
}

void probe_angles(uint64_t player_dti) {
    static std::unordered_map<std::string, int> hits;
    static int moving[2] = {0, 0}, samples = 0;
    static float last_yaw = 0, last_pitch = 0;
    const uint64_t cams = rd<uint64_t>(g_main + kCameraInstance), unitmgr = rd<uint64_t>(g_main + kUnitInstance);
    uint64_t cam = 0;
    for (int k = 0; cams && k < 8 && !cam; ++k) {
        const uint64_t vp = cams + 0x40 + 0x1a0ull * k;
        if (rd<uint8_t>(vp + 0x20)) cam = rd<uint64_t>(vp + 0x8);
    }
    float p[3], t[3];
    if (!cam || !peek(cam + 0x60, p, sizeof p) || !peek(cam + 0x80, t, sizeof t)) return;
    float fx = t[0] - p[0], fy = t[1] - p[1], fz = t[2] - p[2];
    const float n = std::sqrt(fx * fx + fy * fy + fz * fz);
    if (n < 1e-3f) return;
    fx /= n, fy /= n, fz /= n;
    const float yaw = std::atan2(fx, fz), pitch = std::asin(fy);
    const bool turning = std::fabs(wrap(yaw - last_yaw)) > 0.03f || std::fabs(pitch - last_pitch) > 0.03f;
    last_yaw = yaw, last_pitch = pitch;
    NnsdkInput* in = host().input;
    const int zl = in && (in->buttons.load() & (1ull << 8)) ? 1 : 0;
    std::vector<Region> regions;
    regions.push_back({"cam", cam, 0x3000});
    for (uint32_t o = 0; o < 0x1000; o += 8) {
        const uint64_t q = rd<uint64_t>(cam + o);
        if (q < 0x100000 || (q & 7) || in_main(q) || q == cam || regions.size() > 40) continue;
        Region r{};
        snprintf(r.tag, sizeof r.tag, "cam+%x>", o);
        r.addr = q, r.size = 0x1000;
        regions.push_back(r);
    }
    int pl = 0;
    for (uint32_t l = 0; unitmgr && l < rd<uint32_t>(unitmgr + 0xe50) && l < 64; ++l)
        for (uint64_t u = rd<uint64_t>(unitmgr + 0x268 + 0x30ull * l), c = 0; u && c < 4096; ++c, u = rd<uint64_t>(u + 0x20))
            if (is_a(dti_of(u), player_dti)) {
                Region r{};
                snprintf(r.tag, sizeof r.tag, "%s", dti_name(dti_of(u)).c_str());
                r.addr = u, r.size = 0x8000;
                regions.push_back(r);
                ++pl;
            }
    if (turning) {
        ++moving[zl];
        static std::vector<float> buf(0x8000 / 4);
        const float want[6] = {yaw, -yaw, wrap(yaw + kPiF), wrap(-yaw + kPiF), pitch, -pitch};
        static const char* names[6] = {"yaw", "-yaw", "yaw+pi", "-yaw+pi", "pitch", "-pitch"};
        for (const Region& r : regions) {
            if (!peek(r.addr, buf.data(), r.size)) continue;
            for (uint32_t i = 0; i < r.size / 4; ++i) {
                const float v = buf[i];
                if (!(v > -7 && v < 7)) continue;
                for (int k = 0; k < 6; ++k) {
                    const float d = k < 4 ? std::fabs(wrap(v - want[k])) : std::fabs(v - want[k]);
                    if (d < 0.03f) ++hits[std::string(r.tag) + " +" + std::to_string(i * 4) + " " + names[k] + (zl ? " ZL" : "")];
                }
            }
        }
    }
    if (++samples % 100) return;
    printf("[aim] angles: %d turning samples (%d with ZL); cam %s, %d players\n", moving[0] + moving[1], moving[1],
           dti_name(dti_of(cam)).c_str(), pl);
    for (const auto& [key, count] : hits) {
        const int total = moving[key.size() > 3 && key.compare(key.size() - 3, 3, " ZL") == 0 ? 1 : 0];
        if (total >= 8 && count * 10 >= total * 7) printf("[aim] angle %s: %d / %d\n", key.c_str(), count, total);
    }
    fflush(stdout);
}

// Step 3 (DEBUG, <data>/aim_test): which of the angle copies found by step 2 turns the view when written. Each ZL
// press tries the next one: 0.3 s after the press it notes the camera's yaw, adds 0.35 rad (20 degrees) to that
// float (or takes it away, for a -yaw copy), and 0.4 s later logs how far the view turned ("[aim] test ...").
struct Candidate {
    const char* tag;
    uint32_t ptr_off;  // 0: in the camera itself; else the pointer in the camera to the object holding it
    uint32_t off;
    float sign;
};
constexpr Candidate kCandidates[] = {
    {"cam+1c0 yaw", 0, 0x1c0, 1},   {"cam+1d0 -yaw", 0, 0x1d0, -1},   {"cam+1964 yaw", 0, 0x1964, 1},
    {"cam+196c yaw", 0, 0x196c, 1}, {"cam+1e0>2c4 yaw", 0x1e0, 0x2c4, 1}, {"cam+1e0>2cc yaw", 0x1e0, 0x2cc, 1},
};

uint64_t screen_camera() {
    const uint64_t cams = rd<uint64_t>(g_main + kCameraInstance);
    for (int k = 0; cams && k < 8; ++k) {
        const uint64_t vp = cams + 0x40 + 0x1a0ull * k;
        if (rd<uint8_t>(vp + 0x20)) return rd<uint64_t>(vp + 0x8);
    }
    return 0;
}

bool camera_yaw(uint64_t cam, float& yaw) {
    float p[3], t[3];
    if (!peek(cam + 0x60, p, sizeof p) || !peek(cam + 0x80, t, sizeof t)) return false;
    yaw = std::atan2(t[0] - p[0], t[2] - p[2]);
    return true;
}

bool poke_float(uint64_t addr, float v) {
    iovec local{&v, sizeof v}, remote{reinterpret_cast<void*>(addr), sizeof v};
    return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(sizeof v);
}

void test_loop(const std::string& flag) {
    static int next = 0;
    bool was = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (access(flag.c_str(), F_OK) != 0) continue;
        NnsdkInput* in = host().input;
        const bool zl = in && (in->buttons.load() & (1ull << 8));
        const bool pressed = zl && !was;
        was = zl;
        if (!pressed) continue;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const uint64_t cam = screen_camera();
        const Candidate& c = kCandidates[next % (sizeof kCandidates / sizeof *kCandidates)];
        ++next;
        float before, after, v;
        const uint64_t holder = c.ptr_off ? rd<uint64_t>(cam + c.ptr_off) : cam;
        if (!cam || !holder || !camera_yaw(cam, before) || !peek(holder + c.off, &v, sizeof v)) {
            printf("[aim] test %s: can't read\n", c.tag);
            fflush(stdout);
            continue;
        }
        poke_float(holder + c.off, v + 0.35f * c.sign);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        camera_yaw(cam, after);
        float now = 0;
        peek(holder + c.off, &now, sizeof now);
        printf("[aim] test %s: value %.3f -> wrote %.3f, now %.3f; view turned %.1f degrees (want 20)\n", c.tag, v,
               v + 0.35f * c.sign, now, wrap(after - before) * 180 / kPiF);
        fflush(stdout);
    }
}

void loop() {
    const char* data = getenv("NIER_DATA");
    const std::string flag = std::string(data ? data : ".") + "/aim_probe";
    uint64_t player_dti = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (access(flag.c_str(), F_OK) != 0) continue;
        if (!player_dti) {
            uint64_t root = g_main + kUnitDti;  // sUnit's DTI; up to the root
            for (int i = 0; i < 32 && rd<uint64_t>(root + 0x20); ++i) root = rd<uint64_t>(root + 0x20);
            player_dti = find_dti(root, "uPlayer");
            if (!player_dti) continue;
        }
        probe_angles(player_dti);
    }
}

// ---- The aim assist (mhr.ini aim_assist = 1 weak, 2 medium, 3 strong; the settings menu's Gameplay > Aim assist) ----
//
// Snap, follow and deceleration while aiming, as in later Resident Evils (see re6_aim_sticks). Nothing else changes:
// only this device's camera and the stick its player gives.
// Camera (uCameraCtrl, from sCamera's first viewport on): +0x60 position, +0x80 the point it looks at (centimetres,
// y up); the angles it turns to: +0x1960 pitch, +0x1964 yaw, radians, yaw = atan2(x, z) and pitch = asin(y) of the
// view's direction (found by writing each copy: only these turn the view and stay, the others are overwritten).

struct Vec {
    float x, y, z;
};
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec unit(Vec a) {
    const float n = std::sqrt(dot(a, a));
    return n > 1e-6f ? Vec{a.x / n, a.y / n, a.z / n} : Vec{0, 0, 0};
}

constexpr float kAimHeight = 150.0f, kMaxDistance = 4000.0f;
constexpr uint32_t kPitch = 0x1960, kYaw = 0x1964;
constexpr int32_t kPlayerStick = 2000;  // any deliberate push or drag: the player is turning the camera
constexpr int64_t kSnapNs = 300'000'000;
constexpr float kLeadS = 0.025f;  // the follow aims this far ahead of the head's movement (about the frame it lags)
struct Level {
    float cone_deg;     // the snap's reach from the crosshair
    float follow;       // how much of the target's movement the follow keeps up with (1: all of it)
    float break_deg;    // how far the player moves the crosshair off the head before the follow lets go
    float body_slow, head_slow;  // the player's stick on an enemy's body, on a head
};
constexpr Level kLevels[4] = {{0, 0, 0, 1, 1},
                              {10.0f, 0.50f, 3.0f, 0.85f, 0.75f},
                              {20.0f, 0.80f, 5.0f, 0.75f, 0.60f},
                              {35.0f, 1.00f, 8.0f, 0.60f, 0.45f}};

std::atomic<uint64_t> g_enemy_class{0};

uint64_t enemy_class() {
    uint64_t d = g_enemy_class.load(std::memory_order_relaxed);
    if (d) return d;
    uint64_t root = g_main + kUnitDti;
    for (int i = 0; i < 32 && rd<uint64_t>(root + 0x20); ++i) root = rd<uint64_t>(root + 0x20);
    d = find_dti(root, "uEnemy");
    g_enemy_class.store(d, std::memory_order_relaxed);
    return d;
}

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

int level() {  // aim_assist from mhr.ini, read again once a second
    static std::atomic<int64_t> next{0};
    static std::atomic<int> cached{0};
    const int64_t t = now_ns();
    if (t >= next.load(std::memory_order_relaxed)) {
        next.store(t + 1'000'000'000, std::memory_order_relaxed);
        const int v = static_cast<int>(ini::number("aim_assist"));
        cached.store(v < 0 ? 0 : v > 3 ? 3 : v, std::memory_order_relaxed);
    }
    return cached.load(std::memory_order_relaxed);
}

// Whether a class under uEnemy is one to aim at: not the people the game also makes "enemies" (civilians, survivors,
// hostages, corpses, BSAA soldiers), nor helicopters and vehicles. Bosses are. (The same lists as re6_enemies.cpp's.)
bool hostile(uint64_t dti) {
    static std::unordered_map<uint64_t, bool> known;
    static std::mutex m;
    std::lock_guard lock(m);
    if (auto it = known.find(dti); it != known.end()) return it->second;
    const std::string name = dti_name(dti);
    bool ok = true;
    if (name.size() >= 7 && name.compare(0, 3, "uEm") == 0) {
        const int id = atoi(name.c_str() + 3);
        if (id == 5015 || id == 5050 || id == 5457) ok = false;               // a corpse, BSAA soldiers, an old lady
        if (id >= 5100 && id < 5200 && id != 5181 && id != 5191) ok = false;  // civilians (not the police, firemen zombies)
        if (id >= 5070 && id < 5090) ok = false;                              // Chris's civilians and their families
        if (id >= 5300 && id < 5350) ok = false;                              // corpses, hostages, calls for help
        if (id >= 5450 && id < 5500) ok = false;                              // the survivors (Ben, Alex, Nancy...)
        if (id >= 5800 && id < 6000) ok = false;                              // BSAA soldiers (Marco, Keaton...)
        if (id >= 9900) ok = false;                                           // helicopters, cars, bikes
    }
    known[dti] = ok;
    return ok;
}

std::atomic<uint64_t> g_player_class{0};
uint64_t player_class() {
    uint64_t d = g_player_class.load(std::memory_order_relaxed);
    if (d) return d;
    uint64_t root = g_main + kUnitDti;
    for (int i = 0; i < 32 && rd<uint64_t>(root + 0x20); ++i) root = rd<uint64_t>(root + 0x20);
    d = find_dti(root, "uPlayer");
    g_player_class.store(d, std::memory_order_relaxed);
    return d;
}

// What a unit is, by its vtable (one a class): asked of the class tree once and remembered. Every read here is a system
// call (peek), and the walks below asked the tree about every unit on sUnit's lines each time: in a church full of
// people, with ZL held, 2.6 ms of each frame on the game's thread (71 fps for 87, 2026-11-28). Now a walk is one read a
// unit, and a few more for each enemy to aim at.
struct Kind {
    bool enemy, hostile, player;
};
Kind kind_of(uint64_t vt) {
    static std::unordered_map<uint64_t, Kind> known;
    static std::mutex m;
    if (!in_main(vt)) return {};
    {
        std::lock_guard lock(m);
        if (auto it = known.find(vt); it != known.end()) return it->second;
    }
    const uint64_t enemy = enemy_class(), player = player_class();
    const uint64_t dti = dti_of_vt(vt);
    Kind k{};
    k.enemy = dti && enemy && is_a(dti, enemy);
    k.hostile = k.enemy && hostile(dti);
    k.player = dti && player && is_a(dti, player);
    if (enemy && player) {  // (else not remembered: the class tree isn't all there yet)
        std::lock_guard lock(m);
        known[vt] = k;
    }
    return k;
}

// Every unit on sUnit's lines: f(the unit, its vtable), false to stop. One read a unit: its vtable (+0) and the next
// one (+0x20) together.
template <class F> void each_unit(F&& f) {
    const uint64_t unitmgr = rd<uint64_t>(g_main + kUnitInstance);
    if (!unitmgr) return;
    const uint32_t lines = rd<uint32_t>(unitmgr + 0xe50);
    for (uint32_t l = 0; l < lines && l < 64; ++l) {
        uint64_t e = rd<uint64_t>(unitmgr + 0x268 + 0x30ull * l);
        for (uint32_t n = 0; e && n < 4096; ++n) {
            uint64_t words[5];
            if (!peek(e, words, sizeof words)) break;
            if (!f(e, words[0])) return;
            e = words[4];
        }
    }
}

// The enemy's head: joint 4 of its skeleton (the top of the neck chain for every enemy seen: about 156 cm on a standing
// zombie, 37 cm on one crawling). The skeleton: +0x568 the joints (0xc0 bytes each, the world position at +0x50),
// +0x560 how many (u32). Without one, kAimHeight above its feet (+0x60).
struct Skeleton {
    uint32_t count, pad;
    uint64_t joints;
};
Skeleton skeleton_of(uint64_t e) {  // (+0x560 and +0x568, in one read)
    Skeleton k{};
    if (!peek(e + 0x560, &k, sizeof k)) k = {};
    return k;
}
bool head_of(uint64_t e, Vec& p) {
    const Skeleton sk = skeleton_of(e);
    const uint64_t joints = sk.joints;
    const uint32_t count = sk.count;
    float w[4];
    if (joints && count > 5 && count < 512 && peek(joints + 4 * 0xc0 + 0x50, w, sizeof w) && w[3] == 1.0f) {
        p = {w[0], w[1], w[2]};
        return true;
    }
    if (!peek(e + 0x60, &p, sizeof p)) return false;
    p.y += kAimHeight;
    return true;
}

// Alive: the hit points the damage code uses (0x970c40: s16 +0x1368 now, +0x136a the most; the player's are the same
// fields). Without a maximum the class doesn't keep them there: taken as alive.
bool alive(uint64_t e) {
    int16_t hp[2] = {};
    if (!peek(e + 0x1368, hp, sizeof hp)) return false;
    return hp[1] <= 0 || hp[0] > 0;
}

// Is e still one of the enemies on sUnit's lines (it may have gone: dead, or the area unloaded)?
// What the game's thread (re6_aim_sticks) and the aim's own thread (aim_worker) tell each other. The walks of every unit
// are the worker's: the game's thread only reads what it left (and the target's own few fields).
std::atomic<int> g_aim_level{0};         // the strength while ZL is held, else 0
std::atomic<int64_t> g_aim_seen{0};      // when re6_aim_sticks last ran with ZL held
std::atomic<uint64_t> g_aim_cam{0};      // the camera then
std::atomic<uint64_t> g_aim_target{0};   // the enemy being followed, or 0
std::atomic<uint64_t> g_aim_gone{0};     // a followed enemy the worker no longer finds on the lines
std::atomic<float> g_aim_slow{1.0f};     // slow_factor, as the worker last found it

// Asked every 4 ms while a target is followed: that it is still an enemy and alive (two reads), and that the worker
// still finds it on sUnit's lines.
bool still_there(uint64_t e) {
    if (g_aim_gone.load(std::memory_order_relaxed) == e) return false;
    return kind_of(rd<uint64_t>(e)).enemy && alive(e);
}

// The enemy whose head is nearest the crosshair inside the cone, or 0.
uint64_t pick_target(uint64_t cam, float cone_deg) {
    Vec pos, look;
    if (!peek(cam + 0x60, &pos, sizeof pos) || !peek(cam + 0x80, &look, sizeof look)) return 0;
    const Vec f = unit(look - pos);
    if (dot(f, f) < 0.5f) return 0;
    if (!enemy_class()) return 0;
    const float cone = std::cos(cone_deg * kPiF / 180.0f);
    uint64_t best = 0;
    float best_cos = cone;
    each_unit([&](uint64_t e, uint64_t vt) {
        if (!kind_of(vt).hostile || !alive(e)) return true;
        Vec p;
        if (!head_of(e, p)) return true;
        const Vec d = p - pos;
        const float dist = std::sqrt(dot(d, d));
        if (dist < 50.0f || dist > kMaxDistance) return true;
        const float c = dot(d, f) / dist;
        if (c > best_cos) best_cos = c, best = e;
        return true;
    });
    return best;
}

// The view doesn't point exactly where the written angles say: the game adds its own bit, and it isn't a constant (the
// old measure, smoothed over every lock, went from -3.8 to +3.0 degrees sideways: the crosshair beside the head). So
// the view itself (+0x60 to +0x80) is what's aimed: each time it has moved on (a new frame), what it is still off the
// aim point goes, in part, into a correction added to what is written. Kept from one lock to the next (the bit the game
// adds changes slowly), at most kMaxCorrection.
constexpr float kCorrectionGain = 0.6f;  // of each frame's error (the view is a frame behind what is written)
constexpr float kMaxCorrection = 6.0f * kPiF / 180.0f;
float g_corr_yaw = 0, g_corr_pitch = 0;

// The view's direction now, as angles; false if it can't be read.
bool view_angles(uint64_t cam, float& yaw, float& pitch, Vec* raw = nullptr) {
    Vec pos, look;
    if (!peek(cam + 0x60, &pos, sizeof pos) || !peek(cam + 0x80, &look, sizeof look)) return false;
    const Vec d = unit(look - pos);
    if (dot(d, d) < 0.5f) return false;
    if (raw) *raw = d;
    yaw = std::atan2(d.x, d.z);
    pitch = std::asin(d.y);
    return true;
}

// Steers the view onto (yaw, pitch): the correction updated from the view's error when the view has moved on since last
// time (else the same frame's error would be added again), then the angles written.
void steer(uint64_t cam, float yaw, float pitch) {
    static Vec last{};
    float vy, vp;
    Vec raw;
    if (view_angles(cam, vy, vp, &raw) && (raw.x != last.x || raw.y != last.y || raw.z != last.z)) {
        last = raw;
        const float ey = wrap(yaw - vy), ep = pitch - vp;
        if (std::fabs(ey) < 10.0f * kPiF / 180.0f && std::fabs(ep) < 10.0f * kPiF / 180.0f) {  // (else a camera cut)
            g_corr_yaw = std::clamp(g_corr_yaw + kCorrectionGain * ey, -kMaxCorrection, kMaxCorrection);
            g_corr_pitch = std::clamp(g_corr_pitch + kCorrectionGain * ep, -kMaxCorrection, kMaxCorrection);
        }
    }
    float p = pitch + g_corr_pitch;
    p = p > 1.2f ? 1.2f : p < -1.2f ? -1.2f : p;
    poke_float(cam + kYaw, wrap(yaw + g_corr_yaw));
    poke_float(cam + kPitch, p);
}

// What the lock is aiming at, for the log: the target's head and every joint's height above its feet (does the
// skeleton follow it when it lies down?). At the lock and once a second while it lasts.
void log_target(uint64_t e, const char* why) {
    Vec feet{}, head{};
    peek(e + 0x60, &feet, sizeof feet);
    head_of(e, head);
    const uint64_t joints = rd<uint64_t>(e + 0x568);
    const uint32_t count = rd<uint32_t>(e + 0x560);
    int16_t hp[2] = {};
    peek(e + 0x1368, hp, sizeof hp);
    printf("[aim] %s %s %#lx: hp %d/%d, head %.0f %.0f %.0f, feet %.0f %.0f %.0f, %u joints:", why,
           dti_name(dti_of(e)).c_str(), (unsigned long)e, hp[0], hp[1], head.x, head.y, head.z, feet.x, feet.y, feet.z, count);
    for (uint32_t k = 0; joints && k < count && k < 64; ++k) {
        float w[4];
        if (!peek(joints + k * 0xc0 + 0x50, w, sizeof w)) break;
        printf(" %u:%.0f", k, w[1] - feet.y);
    }
    printf("\n");
    fflush(stdout);
}

// The view's direction to a point, as the camera's angles (yaw = atan2(x, z), pitch = asin(y)).
bool angles_to(Vec from, Vec to, float& yaw, float& pitch) {
    const Vec d = unit(to - from);
    if (dot(d, d) < 0.5f) return false;
    yaw = std::atan2(d.x, d.z);
    pitch = std::asin(d.y);
    return true;
}

// How much to slow the player's aim now (1: not at all): the crosshair on an enemy's body (within ~30 cm of one of
// its joints), or on its head (within ~18 cm of joint 4).
float slow_factor(uint64_t cam, const Level& lv) {
    Vec pos, look;
    if (!peek(cam + 0x60, &pos, sizeof pos) || !peek(cam + 0x80, &look, sizeof look)) return 1.0f;
    const Vec f = unit(look - pos);
    if (!enemy_class()) return 1.0f;
    float slow = 1.0f;
    bool on_head = false;
    const float near_cos = std::cos(20.0f * kPiF / 180.0f);
    static std::vector<uint8_t> bones;  // (one thread only: aim_worker)
    each_unit([&](uint64_t e, uint64_t vt) {
        if (!kind_of(vt).hostile || !alive(e)) return true;
        Vec head;
        if (!head_of(e, head)) return true;
        Vec d = head - pos;
        float dist = std::sqrt(dot(d, d));
        if (dist < 50.0f || dist > kMaxDistance || dot(d, f) / dist < near_cos) return true;
        if (std::acos(std::fmin(1.0f, dot(d, f) / dist)) < std::atan(18.0f / dist)) {
            on_head = true;
            return false;
        }
        // Its joints (0xc0 bytes each, the position at +0x50), all in one read; one at a time if that can't be done
        const Skeleton sk = skeleton_of(e);
        const uint64_t joints = sk.joints;
        const uint32_t count = sk.count;
        if (!joints || count >= 512) return true;
        bones.resize(size_t{count} * 0xc0);
        const bool whole = count && peek(joints, bones.data(), bones.size());
        for (uint32_t k = 0; k < count; ++k) {
            float w[4];
            if (whole) memcpy(w, bones.data() + size_t{k} * 0xc0 + 0x50, sizeof w);
            else if (!peek(joints + k * 0xc0 + 0x50, w, sizeof w)) break;
            if (w[3] != 1.0f) break;
            d = Vec{w[0], w[1], w[2]} - pos;
            dist = std::sqrt(dot(d, d));
            if (dist > 1.0f && std::acos(std::fmin(1.0f, dot(d, f) / dist)) < std::atan(30.0f / dist)) {
                slow = std::fmin(slow, lv.body_slow);
                break;
            }
        }
        return true;
    });
    return on_head ? lv.head_slow : slow;
}

// The aim's own thread: while ZL is held (re6_aim_sticks says so), every 8 ms, how much to slow the player's stick and
// whether the followed enemy is still on the lines (gone after two walks without it: the lines may change under a
// walk). These walks were on the game's thread, in its frame; asleep 15 ms at a time while nobody aims.
void aim_worker() {
    pthread_setname_np(pthread_self(), "Re6Aim");
    uint64_t followed = 0;
    int misses = 0;
    for (;;) {
        const int lv = g_aim_level.load(std::memory_order_relaxed);
        if (lv < 1 || lv > 3 || now_ns() - g_aim_seen.load(std::memory_order_relaxed) > 200'000'000) {
            g_aim_slow.store(1.0f, std::memory_order_relaxed);
            followed = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }
        if (const uint64_t cam = g_aim_cam.load(std::memory_order_relaxed))
            g_aim_slow.store(slow_factor(cam, kLevels[lv]), std::memory_order_relaxed);
        if (const uint64_t e = g_aim_target.load(std::memory_order_relaxed)) {
            if (e != followed) followed = e, misses = 0;
            bool found = false;
            each_unit([&](uint64_t u, uint64_t) {
                found = u == e;
                return !found;
            });
            misses = found ? 0 : misses + 1;
            if (misses >= 2) g_aim_gone.store(e, std::memory_order_relaxed);
        } else {
            followed = 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

}  // namespace

// From hid.cpp fill_state, every time the game reads the pad (on the game's thread, before it moves the camera), with
// the player's right stick. While ZL is held:
// - Snap: when it goes down, the enemy whose head is nearest the crosshair inside the strength's cone is the target,
//   and for kSnapNs (the gun coming up, the camera moving to the shoulder) the camera is turned onto its head.
// - Follow: then the camera is set on the target's head every few ms (a little ahead of its movement, so a swaying
//   head doesn't leave it behind), plus the player's offset: while the player turns the camera, where they leave the
//   crosshair relative to the head is kept. Once that offset passes the strength's break_deg (the player moved off
//   it, or below full strength the target outran it), or the target is gone, the follow ends.
// - Deceleration: the player's stick is slowed while the crosshair is on an enemy, more on a head (any enemy).
// ZL up: all of it stops.
void re6_aim_sticks(uint64_t buttons, int32_t& rx, int32_t& ry) {
    if (!g_main) return;
    static bool was_aiming = false, have_prev = false;
    static uint64_t target = 0;
    static int64_t snap_until = 0, next = 0, next_log = 0;
    static float prev_yaw = 0, prev_pitch = 0, off_yaw = 0, off_pitch = 0, vel_yaw = 0, vel_pitch = 0;
    static int64_t prev_t = 0;
    const bool aiming = (buttons & (1ull << 8)) != 0;  // ZL
    const bool pressed = aiming && !was_aiming;
    was_aiming = aiming;
    const int lv = aiming ? level() : 0;
    // (the followed enemy, for the worker too)
    auto follow = [&](uint64_t e) {
        target = e;
        g_aim_target.store(e, std::memory_order_relaxed);
    };
    if (!lv) {
        if (target) follow(0);
        g_aim_level.store(0, std::memory_order_relaxed);
        return;
    }
    const Level& L = kLevels[lv];
    const int64_t t = now_ns();
    const uint64_t cam = screen_camera();
    if (!cam) return;
    g_aim_cam.store(cam, std::memory_order_relaxed);
    g_aim_seen.store(t, std::memory_order_relaxed);
    g_aim_level.store(lv, std::memory_order_relaxed);
    static std::once_flag worker;
    std::call_once(worker, [] { std::thread(aim_worker).detach(); });
    if (pressed) {
        g_aim_gone.store(0, std::memory_order_relaxed);
        follow(pick_target(cam, L.cone_deg));
        snap_until = t + kSnapNs;
        have_prev = false;
        off_yaw = off_pitch = vel_yaw = vel_pitch = 0;
        next = 0;
        if (target) {
            log_target(target, "lock on");
            printf("[aim] view correction %.2f / %.2f degrees (yaw / pitch)\n", g_corr_yaw * 57.2958f, g_corr_pitch * 57.2958f);
            next_log = t + 1'000'000'000;
        }
    }
    const float slow = g_aim_slow.load(std::memory_order_relaxed);  // (the worker's, at most 8 ms old)
    const bool player_turns = int64_t{rx} * rx + int64_t{ry} * ry > int64_t{kPlayerStick} * kPlayerStick;
    // (slowed on an enemy, but not while the player is turning away from the one being followed: letting go is easy)
    if (slow < 1.0f && !(target && player_turns)) rx = static_cast<int32_t>(rx * slow), ry = static_cast<int32_t>(ry * slow);
    if (!target || t < next) return;
    next = t + 4'000'000;  // every 4 ms at most (the game reads the pad several times a frame)
    Vec pos, head;
    float yaw, pitch;
    if (!still_there(target) || !peek(cam + 0x60, &pos, sizeof pos) || !head_of(target, head) ||
        !angles_to(pos, head, yaw, pitch)) {
        printf("[aim] follow ends: the target is gone or dead\n");
        follow(0);
        return;
    }
    // How fast the head moves across the view (radians a second, smoothed), for the lead below
    const float dt = have_prev ? std::fmax(0.002f, std::fmin(0.1f, (t - prev_t) * 1e-9f)) : 0.0f;
    if (have_prev) {
        vel_yaw = 0.5f * vel_yaw + 0.5f * wrap(yaw - prev_yaw) / dt;
        vel_pitch = 0.5f * vel_pitch + 0.5f * (pitch - prev_pitch) / dt;
    }
    if (t < snap_until && !player_turns) {  // snap: onto the head
        steer(cam, yaw, pitch);
        off_yaw = off_pitch = 0;
    } else if (player_turns) {
        // The player adjusts: where they put the crosshair (the view itself), relative to the head, is kept from now on
        snap_until = 0;
        float vy, vp;
        if (view_angles(cam, vy, vp)) off_yaw = wrap(vy - yaw), off_pitch = vp - pitch;
        if (std::sqrt(off_yaw * off_yaw + off_pitch * off_pitch) > L.break_deg * kPiF / 180.0f) {
            printf("[aim] follow ends: the crosshair left the target\n");
            follow(0);
            return;
        }
    } else {
        // Follow: the head (plus the player's offset), led by kLeadS of its movement, set each time (no drift). Below
        // full strength the part of the head's movement not kept up with goes into the offset: a fast target gets away
        snap_until = 0;
        if (have_prev && L.follow < 1.0f) {
            off_yaw -= (1.0f - L.follow) * wrap(yaw - prev_yaw);
            off_pitch -= (1.0f - L.follow) * (pitch - prev_pitch);
            if (std::sqrt(off_yaw * off_yaw + off_pitch * off_pitch) > L.break_deg * kPiF / 180.0f) {
                printf("[aim] follow ends: the target got away\n");
                follow(0);
                return;
            }
        }
        steer(cam, yaw + off_yaw + vel_yaw * kLeadS * L.follow, pitch + off_pitch + vel_pitch * kLeadS * L.follow);
    }
    prev_t = t;
    if (t >= next_log) log_target(target, "on"), next_log = t + 1'000'000'000;
}

// The player characters on sUnit's lines (this device's player, the partner), for re6_cheats.cpp
void re6_players(std::vector<uint64_t>& out) {
    out.clear();
    if (!g_main) return;
    if (!player_class()) return;
    each_unit([&](uint64_t u, uint64_t vt) {
        if (kind_of(vt).player) out.push_back(u);
        return true;
    });
}

void start_re6_aim(const NnsdkHost& host) {
    const Re6Version* ver = re6_version(host);
    if (!ver) return;
    kUnitInstance = ver->unit, kCameraInstance = ver->render, kUnitDti = ver->unit_dti;
    g_main = reinterpret_cast<uint64_t>(host.main_base);
    g_main_end = g_main + host.main_size;
    g_text_end = g_main + host.main_text_size;
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(loop).detach();
        const char* data = getenv("NIER_DATA");
        std::thread(test_loop, std::string(data ? data : ".") + "/aim_test").detach();
    });
}

}  // namespace nnsdk
