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
#include "nnsdk/re6_sight.h"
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

// The enemy's skeleton: +0x568 the joints, +0x560 how many (u32). A joint is 0xc0 bytes: +0x10 its length (from its
// parent; float), +0x14 how deep it is in the tree (u32), +0x50 its world position (x, y, z, 1), +0xa1 its parent's
// index (u8; 0xff: none) and +0xa3 its number (u8): what the bone is for, the same in every model that shares
// animations (in a person's: 1 the hips, 2 and 3 the spine, 4 the head, 5 to 13 the arms, 16 to 23 the legs). The
// numbers and parents are the model file's (.mod: checked on the zombie, the dog and the crow, 2026-11-29), and the hit
// shapes (soft\chara\em\emNNNN\hit\emNNNN, rHitGeometry) name their bones by them.
struct Skeleton {
    uint32_t count, pad;
    uint64_t joints;
};
Skeleton skeleton_of(uint64_t e) {  // (+0x560 and +0x568, in one read)
    Skeleton k{};
    if (!peek(e + 0x560, &k, sizeof k)) k = {};
    return k;
}
struct Bone {
    uint32_t depth;
    int parent;
    float length;
    Vec at;
    uint8_t number;
};
// The whole skeleton, in one read; false if it can't be had (or is more than 256 joints).
bool bones_of(const Skeleton& sk, std::vector<Bone>& out) {
    static thread_local std::vector<uint8_t> raw;
    out.clear();
    if (!sk.joints || sk.count < 2 || sk.count > 256) return false;
    raw.resize(size_t{sk.count} * 0xc0);
    if (!peek(sk.joints, raw.data(), raw.size())) return false;
    for (uint32_t k = 0; k < sk.count; ++k) {
        const uint8_t* j = raw.data() + size_t{k} * 0xc0;
        Bone b{};
        float w[4];
        memcpy(&b.length, j + 0x10, 4);
        memcpy(&b.depth, j + 0x14, 4);
        memcpy(w, j + 0x50, sizeof w);
        if (b.depth > 64) return false;
        b.at = {w[0], w[1], w[2]};
        b.parent = j[0xa1] < k ? j[0xa1] : -1;
        b.number = j[0xa3];
        out.push_back(b);
    }
    return true;
}

// The skeleton as a tree, for the two walks below. Limbs come in pairs (two children of a joint with the same length,
// in different places: arms, legs, wings, ears); the spine doesn't.
struct Tree {
    const std::vector<Bone>& bones;
    std::vector<std::vector<int>> children;
    explicit Tree(const std::vector<Bone>& b) : bones(b), children(b.size()) {
        for (int k = 1; k < static_cast<int>(b.size()); ++k)
            if (b[k].parent >= 0) children[b[k].parent].push_back(k);
    }
    bool paired(int k) const {
        if (bones[k].parent < 0) return false;
        for (int o : children[bones[k].parent]) {
            if (o == k) continue;
            const Vec d = bones[o].at - bones[k].at;
            if (std::fabs(bones[o].length - bones[k].length) <= 1e-3f * std::fmax(1.0f, bones[k].length) && dot(d, d) > 1.0f) return true;
        }
        return false;
    }
    std::vector<int> onward(int k) const {  // the unpaired children of k with children of their own
        std::vector<int> next;
        for (int c : children[k])
            if (!children[c].empty() && !paired(c)) next.push_back(c);
        return next;
    }
    // From k, for as long as there is just one way onward, and no further than `reach` from k (0: any distance)
    int walk(int k, float reach = 0.0f) const {
        const int start = k;
        for (std::vector<int> next = onward(k); next.size() == 1; next = onward(k)) {
            const Vec d = bones[next[0]].at - bones[start].at;
            if (reach > 0.0f && dot(d, d) > reach * reach) break;
            k = next[0];
        }
        return k;
    }
    float longest() const {  // the two joints furthest apart
        float most = 0;
        for (size_t i = 0; i < bones.size(); ++i)
            for (size_t j = i + 1; j < bones.size(); ++j) {
                const Vec d = bones[i].at - bones[j].at;
                most = std::fmax(most, dot(d, d));
            }
        return std::sqrt(most);
    }
    int with_number(int number) const {
        for (int k = 0; k < static_cast<int>(bones.size()); ++k)
            if (bones[k].number == number) return k;
        return -1;
    }
};

// For an enemy with no head to shoot at (its model has no bone number 4, or none of its damage shapes is on it): what
// to aim at instead, by the class's number (uEmNNNN) and the bones' numbers, from each one's hit shapes (the first group
// with attribute 2, "DAMAGE"). `weak`: a shape with its third part number set (the Shrieker's sac, the flesh under the
// Napad's shell and the like are marked so; taken as its weak point), the biggest of them; otherwise the biggest shape
// it has (its body). b: the shape's other end (-1: a sphere on a alone): the aim is halfway between the two.
// Made from the game's own files (2026-11-29: every uEm*.arc's models and hit shapes, 91 enemies with shapes); none of
// these has been tried in play.
struct AimBones {
    int cls, a, b;
    bool weak;
};
constexpr AimBones kAimBones[] = {
    {2000, 25, -1, true}, {2010, 109, -1, true}, {2020, 80, 83, false}, {2030, 25, -1, true}, {2100, 13, 14, false}, {2140, 28, -1, false},
    {2200, 102, 15, false}, {2220, 16, 29, true}, {2230, 20, 21, false}, {2300, 15, 25, true}, {2310, 15, 5, false}, {2320, 25, -1, false},
    {3100, 32, 34, false}, {4710, 49, -1, false}, {5500, 5, 10, false}, {6201, 53, -1, true}, {6300, 121, -1, true}, {6552, 23, 24, true},
    {7010, 10, 30, false}, {7011, 50, 51, false}, {7020, 10, -1, false}, {7030, 10, -1, false}, {7040, 54, 55, false}, {7050, 10, -1, false},
    {7060, 136, -1, false}, {7070, 10, -1, false}, {7900, 0, -1, false}, {8010, 77, 82, false},
};

// Where to aim on this skeleton, as one joint or halfway between two (second: -1 for one).
//  1. The class is in kAimBones: those bones.
//  2. It has a bone number 4: from it, on along the spine for as long as there is just one way (a person's 4 is the head
//     itself; the dog's is its neck, and the walk ends on its head, 16 cm on), but no further than 15 % of the
//     skeleton's length: on some creatures the one way on from 4 is a tentacle or a tail (20 m of it on one of them).
//     Seen on the skeletons of the zombies, the J'avo, the Napad, the Whopper and the giants (the Ogroman, HAOS, the
//     24 m ones): the head in all of them.
//  3. No number 4 (creatures, things): from the root, the same walk down each of its ways, the deepest end. (This alone
//     was the rule at first: right on zombies, dogs and crows, a chest or a foot on the J'avo and the giants.)
//  4. Nothing: the highest joint.
struct AimJoints {
    int first = -1, second = -1;
};
AimJoints aim_joints(const std::vector<Bone>& bones, int cls) {
    const Tree tree(bones);
    for (const AimBones& t : kAimBones) {
        if (t.cls != cls) continue;
        const int a = tree.with_number(t.a);
        if (a >= 0) return {a, t.b >= 0 ? tree.with_number(t.b) : -1};
    }
    if (const int head = tree.with_number(4); head > 0) return {tree.walk(head, 0.15f * tree.longest()), -1};
    int best = -1;
    for (int start : tree.onward(0)) {
        const int k = tree.walk(start);
        if (best < 0 || bones[k].depth > bones[best].depth) best = k;
    }
    if (best >= 0 && bones[best].depth >= 2) return {best, -1};
    for (int k = 0; k < static_cast<int>(bones.size()); ++k)
        if (best < 0 || bones[k].at.y > bones[best].at.y) best = k;
    return {best, -1};
}

// The class's number: 5210 for uEm5210 (remembered by vtable), or -1.
int class_number(uint64_t e) {
    static std::unordered_map<uint64_t, int> known;
    static std::mutex m;
    const uint64_t vt = rd<uint64_t>(e);
    {
        std::lock_guard lock(m);
        if (auto it = known.find(vt); it != known.end()) return it->second;
    }
    const std::string name = dti_name(dti_of_vt(vt));
    const int number = name.compare(0, 3, "uEm") == 0 && name.size() >= 7 ? atoi(name.c_str() + 3) : -1;
    if (in_main(vt)) {
        std::lock_guard lock(m);
        known[vt] = number;
    }
    return number;
}

// aim_joints of this enemy's skeleton, remembered by where the skeleton is (asked again every 2 s: the place may go to
// another enemy's).
AimJoints aim_of(uint64_t e, const Skeleton& sk) {
    struct Known {
        uint32_t count;
        AimJoints aim;
        int64_t until;
    };
    static std::unordered_map<uint64_t, Known> known;
    static std::mutex m;
    const int64_t t = now_ns();
    {
        std::lock_guard lock(m);
        if (auto it = known.find(sk.joints); it != known.end() && it->second.count == sk.count && t < it->second.until)
            return it->second.aim;
    }
    static thread_local std::vector<Bone> bones;
    const AimJoints aim = bones_of(sk, bones) ? aim_joints(bones, class_number(e)) : AimJoints{};
    std::lock_guard lock(m);
    if (known.size() > 512) known.clear();
    known[sk.joints] = {sk.count, aim, t + 2'000'000'000};
    return aim;
}

// Where to aim on the enemy: its head, or what stands for it (see aim_joints). Without a skeleton, kAimHeight above
// its feet (+0x60).
bool head_of(uint64_t e, Vec& p) {
    const Skeleton sk = skeleton_of(e);
    const AimJoints aim = sk.joints && sk.count > 1 && sk.count < 512 ? aim_of(e, sk) : AimJoints{};
    float w[4];
    if (aim.first >= 0 && peek(sk.joints + size_t(aim.first) * 0xc0 + 0x50, w, sizeof w) && w[3] == 1.0f) {
        p = {w[0], w[1], w[2]};
        float v[4];
        if (aim.second >= 0 && peek(sk.joints + size_t(aim.second) * 0xc0 + 0x50, v, sizeof v) && v[3] == 1.0f)
            p = {(w[0] + v[0]) * 0.5f, (w[1] + v[1]) * 0.5f, (w[2] + v[2]) * 0.5f};
        return true;
    }
    if (!peek(e + 0x60, &p, sizeof p)) return false;
    p.y += kAimHeight;
    return true;
}

// Is it lying down (knocked down, or one of the zombies that lie about until someone comes near: alive to the game, a
// corpse to the eye)? Its skeleton is less than three tenths as tall as it is long. (A dog on its feet is about half as
// tall as it is long, a zombie on its feet nearly all of it, one on the floor a fifth.)
bool lying(uint64_t e) {
    static thread_local std::vector<Bone> bones;
    if (!bones_of(skeleton_of(e), bones)) return false;
    float low = 1e30f, high = -1e30f, longest = 0;
    for (const Bone& b : bones) low = std::fmin(low, b.at.y), high = std::fmax(high, b.at.y);
    for (size_t i = 0; i < bones.size(); ++i)
        for (size_t j = i + 1; j < bones.size(); ++j) {
            const Vec d = bones[i].at - bones[j].at;
            longest = std::fmax(longest, dot(d, d));
        }
    longest = std::sqrt(longest);
    return longest > 60.0f && high - low < 0.3f * longest;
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

// ---- What the camera can see (re6_sight.h) ----
// What the renderer finds of each enemy in front of the camera, at two points: its head and kChestBelow under it. An
// enemy with both behind something (a wall, a door, a pillar, someone else) is not locked onto, and the player's stick
// isn't slowed on it; one whose head is hidden but not what is under it is aimed at there (the head would put the
// crosshair on the wall). Kept up by the aim's thread (watch_sight) whether or not ZL is held, so that the press finds
// it ready; an enemy the renderer has said nothing of yet is Unknown (the press waits a moment for it: see
// re6_aim_sticks).
constexpr float kChestBelow = 30.0f;
enum class Seeing : uint8_t { Unknown, Head, Chest, Hidden };
struct Seen {
    uint64_t e;
    Seeing what;
};
std::mutex g_seen_m;
std::vector<Seen> g_seen;
Seeing seeing(uint64_t e) {
    std::lock_guard lock(g_seen_m);
    for (const Seen& s : g_seen)
        if (s.e == e) return s.what;
    return Seeing::Unknown;
}
bool hidden(uint64_t e) { return seeing(e) == Seeing::Hidden; }
const char* seeing_name(Seeing s) {
    return s == Seeing::Head ? "seen" : s == Seeing::Chest ? "seen below the head" : s == Seeing::Hidden ? "HIDDEN" : "not known yet";
}

// The aim's thread, every 20 ms: the renderer's last answers into g_seen, then who to ask about next: the nearest
// hostile enemies in front of the camera, two points each. A point is hidden after two answers running, or at the first
// if nothing was known of it (an enemy that has just come into view: the press may come at once); seen again at once.
// One the renderer can say nothing of (off the screen, or behind the player's own back) stays as it was.
void watch_sight(uint64_t cam) {
    static uint64_t serial = 0;
    struct Track {
        bool known[2] = {}, hid[2] = {}, asked = false;  // [0] the head, [1] under it
        int strikes[2] = {};
    };
    static std::unordered_map<uint64_t, Track> tracks;
    struct Candidate {
        float dist;
        uint64_t e;
        Vec head;
    };
    static std::vector<Candidate> near;
    Vec pos, look;
    if (!cam || !enemy_class() || !peek(cam + 0x60, &pos, sizeof pos) || !peek(cam + 0x80, &look, sizeof look)) {
        re6_sight_ask(nullptr, 0);
        tracks.clear();
        std::lock_guard lock(g_seen_m);
        g_seen.clear();
        return;
    }
    SightAnswer answers[kSightPoints];
    uint64_t now_serial = 0;
    const int n = re6_sight_answers(answers, kSightPoints, &now_serial);
    if (now_serial != serial) {
        serial = now_serial;
        for (auto& [e, t] : tracks) t.asked = false;
        for (int i = 0; i < n; i++) {
            Track& t = tracks[answers[i].id & ~1ull];
            const int p = static_cast<int>(answers[i].id & 1);
            t.asked = true;
            if (answers[i].sight == Sight::Seen) {
                t.known[p] = true, t.hid[p] = false, t.strikes[p] = 0;
            } else if (answers[i].sight == Sight::Hidden && ++t.strikes[p] >= (t.known[p] ? 2 : 1)) {
                t.known[p] = t.hid[p] = true;
            }
        }
        std::erase_if(tracks, [](const auto& kv) { return !kv.second.asked; });
        std::vector<Seen> now;
        for (const auto& [e, t] : tracks) {
            const bool head_seen = t.known[0] && !t.hid[0], head_hid = t.known[0] && t.hid[0];
            const bool chest_seen = t.known[1] && !t.hid[1], chest_hid = t.known[1] && t.hid[1];
            const Seeing what = head_seen ? Seeing::Head
                                : head_hid ? (chest_seen ? Seeing::Chest : Seeing::Hidden)
                                : chest_seen ? Seeing::Head : chest_hid ? Seeing::Hidden : Seeing::Unknown;
            if (what != Seeing::Unknown) now.push_back({e, what});
        }
        std::lock_guard lock(g_seen_m);
        g_seen.swap(now);
    }
    const Vec f = unit(look - pos);
    const float wide = std::cos(50.0f * kPiF / 180.0f);
    near.clear();
    each_unit([&](uint64_t e, uint64_t vt) {
        if (!kind_of(vt).hostile || !alive(e)) return true;
        Vec p;
        if (!head_of(e, p)) return true;
        const Vec d = p - pos;
        const float dist = std::sqrt(dot(d, d));
        if (dist >= 50.0f && dist <= kMaxDistance && dot(d, f) / dist >= wide) near.push_back({dist, e, p});
        return true;
    });
    const size_t most = kSightPoints / 2;
    if (near.size() > most) {
        std::nth_element(near.begin(), near.begin() + most, near.end(),
                         [](const Candidate& a, const Candidate& b) { return a.dist < b.dist; });
        near.resize(most);
    }
    SightPoint points[kSightPoints];
    int k = 0;
    for (const Candidate& c : near) {
        points[k++] = {c.e, c.head.x, c.head.y, c.head.z};
        points[k++] = {c.e | 1, c.head.x, c.head.y - kChestBelow, c.head.z};
    }
    re6_sight_ask(points, k);
}

// The enemy to lock onto when ZL goes down, or 0: of those inside the cone that the camera can see, the nearest, with
// the crosshair's side counting for less. Each one's distance is stretched by how far off the crosshair it is, up to
// three times at the cone's edge: an enemy at arm's length wins wherever it is in the cone, of two as far away the one
// nearer the crosshair wins, and a far one wins only with the crosshair on it and the near ones well to the side. (It
// was the one nearest the crosshair whatever the distance, behind a wall or not: a far enemy, or the wall in front of
// one, with others at hand.) With `log`, each one considered goes to the log. *unsure: the one picked is one the
// renderer has said nothing of yet.
uint64_t pick_target(uint64_t cam, float cone_deg, bool log = false, bool* unsure = nullptr) {
    Vec pos, look;
    if (!peek(cam + 0x60, &pos, sizeof pos) || !peek(cam + 0x80, &look, sizeof look)) return 0;
    const Vec f = unit(look - pos);
    if (dot(f, f) < 0.5f) return 0;
    if (!enemy_class()) return 0;
    const float cone = cone_deg * kPiF / 180.0f, cone_cos = std::cos(cone);
    uint64_t best = 0;
    float best_score = 1e30f;
    bool best_unsure = false;
    SightAnswer answers[kSightPoints];
    const int answered = log ? re6_sight_answers(answers, kSightPoints, nullptr) : 0;
    each_unit([&](uint64_t e, uint64_t vt) {
        if (!kind_of(vt).hostile || !alive(e)) return true;
        Vec p;
        if (!head_of(e, p)) return true;
        const Vec d = p - pos;
        const float dist = std::sqrt(dot(d, d));
        if (dist < 50.0f || dist > kMaxDistance) return true;
        const float c = dot(d, f) / dist;
        if (c <= cone_cos) return true;
        const float angle = std::acos(std::fmin(1.0f, c));
        const bool down = lying(e);
        // (one on the floor counts as three times as far: taken only with nobody on their feet at hand)
        const float score = dist * (1.0f + 2.0f * angle / cone) * (down ? 3.0f : 1.0f);
        const Seeing what = seeing(e);
        if (log) {
            float drawn = 0, at = 0, below = 0;
            for (int i = 0; i < answered; i++) {
                if (answers[i].id == e) drawn = answers[i].drawn, at = answers[i].distance;
                if (answers[i].id == (e | 1)) below = answers[i].drawn;
            }
            printf("[aim]   candidate %s %#lx: %.0f cm, %.1f degrees off, %sscore %.0f, %s (head joint %d, %.0f cm along the view, "
                   "%.0f drawn there, %.0f below it)\n", dti_name(dti_of(e)).c_str(), (unsigned long)e, dist, angle * 57.2958f,
                   down ? "lying, " : "", score, seeing_name(what), aim_of(e, skeleton_of(e)).first, at, drawn, below);
        }
        if (what != Seeing::Hidden && score < best_score) best_score = score, best = e, best_unsure = what == Seeing::Unknown;
        return true;
    });
    if (unsure) *unsure = best && best_unsure;
    return best;
}

// Where to aim on it: its head, or under it when the head is behind something and that isn't.
bool aim_point(uint64_t e, Vec& p) {
    if (!head_of(e, p)) return false;
    if (seeing(e) == Seeing::Chest) p.y -= kChestBelow;
    return true;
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

// Steers the view onto (yaw, pitch). The view ends a little off what is written (the game adds its own bit, and its
// camera lags): each time the view has moved on (a new frame), what it is off the angles written last goes, in part,
// into a correction added to what is written next. It was what the view was off the TARGET that went in: with a target
// that moves, or a view that can't get there, that grew every frame up to its limit, and was kept for the next lock, so
// the next snap landed 6 degrees off (beside the body, or on the legs: 14 of 41 locks in a session of 2026-11-29 began
// with 1.5 degrees or more of it). Now it starts from nothing at each lock (steer_reset) and measures only what the
// game does to what is written.
float g_written_yaw = 0, g_written_pitch = 0;
bool g_written = false;
void steer_reset() {
    g_corr_yaw = g_corr_pitch = 0;
    g_written = false;
}
void steer(uint64_t cam, float yaw, float pitch) {
    static Vec last{};
    float vy, vp;
    Vec raw;
    if (view_angles(cam, vy, vp, &raw) && (raw.x != last.x || raw.y != last.y || raw.z != last.z)) {
        last = raw;
        const float by = wrap(vy - g_written_yaw), bp = vp - g_written_pitch;  // what the game made of the last ones
        if (g_written && std::fabs(by) < 8.0f * kPiF / 180.0f && std::fabs(bp) < 8.0f * kPiF / 180.0f) {  // (else a camera cut)
            g_corr_yaw = std::clamp(g_corr_yaw + kCorrectionGain * (-by - g_corr_yaw), -kMaxCorrection, kMaxCorrection);
            g_corr_pitch = std::clamp(g_corr_pitch + kCorrectionGain * (-bp - g_corr_pitch), -kMaxCorrection, kMaxCorrection);
        }
    }
    float p = pitch + g_corr_pitch;
    p = p > 1.2f ? 1.2f : p < -1.2f ? -1.2f : p;
    g_written_yaw = wrap(yaw + g_corr_yaw), g_written_pitch = p, g_written = true;
    poke_float(cam + kYaw, g_written_yaw);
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
    // DEBUG (<data>/aim_dump, looked at on each lock): the whole skeleton of each class once, to find which joint is the
    // head on enemies where joint 4 isn't (dogs, the big ones): every joint's 0xc0 bytes, and the unit's words around
    // its hit points.
    if (strcmp(why, "lock on") == 0) {
        static std::vector<uint64_t> dumped;  // (the game's thread only)
        const char* data = getenv("NIER_DATA");
        const uint64_t vt = rd<uint64_t>(e);
        const uint64_t which = vt ^ (uint64_t{count} << 48);  // (a class has more than one skeleton: each one once)
        if (access((std::string(data ? data : ".") + "/aim_dump").c_str(), F_OK) == 0 &&
            std::find(dumped.begin(), dumped.end(), which) == dumped.end()) {
            dumped.push_back(which);
            const std::string name = dti_name(dti_of(e));
            uint8_t near_hp[0x40] = {};
            peek(e + 0x1350, near_hp, sizeof near_hp);
            printf("[aim] dump %s, %u joints, head joint %d, +0x1350:", name.c_str(), count, aim_of(e, skeleton_of(e)).first);
            for (uint8_t b : near_hp) printf(" %02x", b);
            printf("\n");
            for (uint32_t k = 0; joints && k < count && k < 200; ++k) {
                uint8_t j[0xc0];
                if (!peek(joints + k * 0xc0, j, sizeof j)) break;
                float w[4];
                memcpy(w, j + 0x50, sizeof w);
                printf("[aim] dump %s joint %u at %.0f %.0f %.0f:", name.c_str(), k, w[0] - feet.x, w[1] - feet.y, w[2] - feet.z);
                for (size_t i = 0; i < sizeof j; ++i) printf("%s%02x", i % 4 ? "" : " ", j[i]);
                printf("\n");
            }
        }
    }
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
        if (hidden(e)) return true;  // (behind something: the crosshair is on the wall, not on it)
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

// The aim's own thread. While the aim assist is on, what the camera can see (watch_sight), every 20 ms. While ZL is held (re6_aim_sticks says so), every 8 ms, how much to slow the player's stick and whether the
// followed enemy is still on the lines (gone after two walks without it: the lines may change under a walk). These
// walks were on the game's thread, in its frame; asleep 15 ms at a time while nobody aims.
void aim_worker() {
    pthread_setname_np(pthread_self(), "Re6Aim");
    uint64_t followed = 0;
    int misses = 0;
    int64_t next_sight = 0;
    for (;;) {
        const int lv = g_aim_level.load(std::memory_order_relaxed);
        const int64_t t = now_ns();
        const bool aiming = lv >= 1 && lv <= 3 && t - g_aim_seen.load(std::memory_order_relaxed) <= 200'000'000;
        if (t >= next_sight) {
            next_sight = t + 20'000'000;
            watch_sight(level() ? screen_camera() : 0);
        }
        if (!aiming) {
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
    static int64_t snap_until = 0, next = 0, next_log = 0, choose_until = 0, next_choice = 0;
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
        choose_until = 0;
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
    if (pressed) {
        g_aim_gone.store(0, std::memory_order_relaxed);
        steer_reset();
        if (target) follow(0);
        choose_until = t + 100'000'000;
        next_choice = 0;
    }
    // The choice, from the press: at once if the renderer has told of the one that would be picked; if not (it has just
    // come into view), again every 8 ms for up to 100 ms, then with what there is. (The gun takes 300 ms to come up.)
    if (choose_until && t >= next_choice) {
        next_choice = t + 8'000'000;
        bool unsure = false;
        uint64_t pick = pick_target(cam, L.cone_deg, false, &unsure);
        if (!unsure || t >= choose_until) {
            const char* data = getenv("NIER_DATA");
            if (access((std::string(data ? data : ".") + "/aim_dump").c_str(), F_OK) == 0) {  // DEBUG
                printf("[aim] ZL down, strength %d, chosen %.0f ms after:\n", lv, (t - (choose_until - 100'000'000)) * 1e-6);
                pick = pick_target(cam, L.cone_deg, true);
                if (!pick) printf("[aim]   no target\n");
            }
            choose_until = 0;
            follow(pick);
            snap_until = t + kSnapNs;
            have_prev = false;
            off_yaw = off_pitch = vel_yaw = vel_pitch = 0;
            next = 0;
            if (target) {
                log_target(target, "lock on");
                next_log = t + 1'000'000'000;
            }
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
    if (!still_there(target) || !peek(cam + 0x60, &pos, sizeof pos) || !aim_point(target, head) ||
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
        g_written = false;  // (the view is the player's now: nothing to learn of what was written)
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
        std::thread(aim_worker).detach();
        const char* data = getenv("NIER_DATA");
        std::thread(test_loop, std::string(data ? data : ".") + "/aim_test").detach();
    });
}

}  // namespace nnsdk
