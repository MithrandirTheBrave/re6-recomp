// Resident Evil 6: the built-in cheats (the settings menu's Gameplay > Cheats), switches in mhr.ini read once a second.
//
// Code patches (one instruction each, main 1.0.0 / build 2a797a895c35383b): turned on, the instruction is replaced;
// turned off, the one that was there is put back. The addresses come from the community's Atmosphere cheats for this
// build (switch-cheats-db: "rapid fire", "ZOMB NO grab", "1p all enermy hit kill"). (Its "inf reload all ammo", a ret
// at main+0xb285f0, isn't used: that function returns the current weapon's ammo, and a bare ret returns the low half of
// a pointer instead, which here is negative: no ammo, the gun won't fire. Nor its "hitanywhere mode", a ret at
// main+0x3ffe00: that function places every character's hit and attack spheres on their joints, so with it gone the
// spheres stay wherever they were: enemies hit the player from anywhere and keep hitting, one shot kills several, and
// invisible walls appear. Removed 2026-11-28.)
//
// Character values, on every player character on sUnit's lines (this device's player and its partner), ten times a
// second: health (u16 current, u16 max at +0x1368: current set to max), stamina (float at +0x2f38, set to 800) and
// ammo: the weapon slots at +0x5070, 0x28 bytes each (main+0xb206a0 looks them up: +0x8 in use, +0x9 the slot's
// number, +0xa the weapon's id, 0x101..0x11b or 0x110e..0x1112; +0xe three s16 counts, the loaded ammo by its kind,
// read by main+0xb285f0), each gun's count kept at the most it has held (never more: see fill_ammo).
// The offsets are those of the community's cheats for the later build (xtatu, ZiT866, gamerjin, Marloondx); a value
// that doesn't look like one (a max outside 1..20000, a stamina outside 0..2000) is left alone, and logged once.

#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/re6_version.h"
#include "nnsdk/runtime.h"

namespace nnsdk {
bool cheat_write(uint64_t addr, uint64_t value, size_t n);  // cheats.cpp
void re6_players(std::vector<uint64_t>& out);              // re6_aim.cpp

namespace {

struct CodePatch {
    const char* name;  // its switch in mhr.ini
    uint32_t Re6Version::*site;  // where, in this version's main (re6_version.h)
    uint32_t expected, value;    // the game's instruction there, and ours
    uint32_t offset = 0;         // set at start from the version
    uint32_t original = 0;       // read when turned on
    bool on = false;
};

// (the instructions: fmov s0, #1.0 -> fmov s0, wzr; cbz -> nop; b.ge -> nop)
CodePatch g_patches[] = {
    {"re6_cheat_rapid", &Re6Version::rapid_fire, 0x1e2e1000, 0x1e27f000},  // rapid fire
    {"re6_cheat_nograb", &Re6Version::no_grab, 0xb40000c9, 0xd503201f},    // enemies can't grab
    // One hit kills: any damage at all, to any character (1.0.0 main+0x970cc8: "health still >= 1: alive" is skipped),
    // so a falling body brushing an enemy kills it too and crowds die in a chain. Kept as it is (the user's choice,
    // 2026-11-28).
    {"re6_cheat_onehit", &Re6Version::one_hit, 0x540002aa, 0xd503201f},
};

uint64_t g_main = 0;
uint32_t g_game_man = 0;  // where sGameMan's instance pointer is, in main (re6_version.h)

template <class T> bool peek(uint64_t addr, T& out) {  // (a unit freed meanwhile reads as nothing, no crash)
    if (addr < 0x10000) return false;
    iovec local{&out, sizeof out}, remote{reinterpret_cast<void*>(addr), sizeof out};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(sizeof out);
}

void apply_patches() {
    for (CodePatch& p : g_patches) {
        const bool want = ini::on(p.name);
        if (want == p.on || !p.offset) continue;
        const uint64_t at = g_main + p.offset;
        uint32_t now = *reinterpret_cast<const uint32_t*>(at);
        if (want) {
            if (now == p.value) {  // (already patched by a cheat file of the player's)
                p.on = true;
                continue;
            }
            p.original = now;
            p.on = cheat_write(at, p.value, 4);
        } else {
            if (p.original && now == p.value) cheat_write(at, p.original, 4);
            p.on = false;
        }
        printf("[re6 cheats] %s %s (main+%#x: %08x -> %08x)\n", p.name, p.on ? "on" : "off", p.offset, now,
               *reinterpret_cast<const uint32_t*>(at));
        fflush(stdout);
    }
}

// Guns only: not bare hands (0x100), the grenades and the remote bomb (0x113..0x116), the knives and the stun rod
// (0x118..0x11a). (Giving a weapon more than it holds is what made the game drop it: 999 in every slot took the
// handgun away; so the count is only ever put back to what the slot had.)
bool is_gun(uint16_t id) {
    return (id >= 0x101 && id <= 0x112) || id == 0x117 || id == 0x11b || (id >= 0x110e && id <= 0x1112);
}

// Each gun's loaded count is kept at the most it has held since it was seen (a full magazine, after the first reload):
// a shot is put back, nothing is ever added past that.
void fill_ammo(uint64_t pl) {
    struct Seen {
        uint64_t player;
        int slot;
        uint16_t id;
        int16_t most;
    };
    static Seen seen[64];
    static int nseen = 0;
    static bool logged = false;
    for (int i = 0; i < 12; ++i) {
        const uint64_t slot = pl + 0x5070 + 0x28ull * i;
        uint8_t used = 0;
        uint16_t id = 0;
        int16_t ammo = 0;
        if (!peek(slot + 0x8, used) || !peek(slot + 0xa, id) || !peek(slot + 0xe, ammo)) return;
        if (!logged) printf("[re6 cheats] %#lx slot %d: used %u id %#x ammo %d\n", (unsigned long)pl, i, used, id, ammo);
        if (!used || !is_gun(id) || ammo < 0) continue;
        Seen* s = nullptr;
        for (int k = 0; k < nseen && !s; ++k)
            if (seen[k].player == pl && seen[k].slot == i) s = &seen[k];
        if (!s) {
            if (nseen == 64) nseen = 0;  // (a new area's characters: start over)
            s = &seen[nseen++];
            *s = {pl, i, id, ammo};
        }
        if (s->id != id) *s = {pl, i, id, ammo};  // (another weapon in that slot now)
        if (ammo > s->most) s->most = ammo;
        else if (ammo < s->most) cheat_write(slot + 0xe, static_cast<uint16_t>(s->most), 2);
    }
    if (!logged) fflush(stdout);
    logged = true;
}

void apply_values(bool health, bool stamina, bool ammo) {
    static std::vector<uint64_t> players;
    re6_players(players);
    static bool logged_hp = false, logged_st = false;
    for (uint64_t pl : players) {
        if (ammo) fill_ammo(pl);
        if (health) {
            uint16_t hp[2] = {};
            if (peek(pl + 0x1368, hp) && hp[1] >= 1 && hp[1] <= 20000 && hp[0] <= hp[1]) {
                if (hp[0] != hp[1]) cheat_write(pl + 0x1368, hp[1], 2);
            } else if (!logged_hp) {
                logged_hp = true;
                printf("[re6 cheats] health: %#lx+0x1368 doesn't look like health (%u / %u), left alone\n",
                       (unsigned long)pl, hp[0], hp[1]);
            }
        }
        if (stamina) {
            float st = 0;
            if (peek(pl + 0x2f38, st) && std::isfinite(st) && st >= 0 && st <= 2000) {
                if (st < 800.0f) {
                    uint32_t bits;
                    const float full = 800.0f;
                    memcpy(&bits, &full, 4);
                    cheat_write(pl + 0x2f38, bits, 4);
                }
            } else if (!logged_st) {
                logged_st = true;
                printf("[re6 cheats] stamina: %#lx+0x2f38 doesn't look like stamina (%f), left alone\n",
                       (unsigned long)pl, st);
            }
        }
    }
    static int64_t next_log = 0;  // (once a minute while on: what the players have)
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if ((health || stamina || ammo) && now >= next_log && !players.empty()) {
        next_log = now + 60;
        for (uint64_t pl : players) {
            uint16_t hp[2] = {};
            float st = 0;
            peek(pl + 0x1368, hp);
            peek(pl + 0x2f38, st);
            printf("[re6 cheats] player %#lx: health %u / %u, stamina %.1f\n", (unsigned long)pl, hp[0], hp[1], st);
        }
    }
    fflush(stdout);
}

// Extra Content's clock doesn't run down (re6_cheat_time). The seconds left are a float kept twice in sGameMan, at
// +0x3df0 and +0x4698 (found 2026-11-29, game 1.0.2, The Mercenaries: both went 83.87, 80.86, 77.83 in snapshots 3 s
// apart; nothing else in sGameMan's 36560 bytes went down with the time. sGameMan's instance: its DTI + 0x38). Ten times
// a second: what it has gone down by is put back; when it has gone up (a time bonus) or is another clock altogether
// (5 s or more below: a new game), that is the time held from then on. Left alone unless the two are the same sensible
// number: no clock running, or not the fields they are in 1.0.2 (1.0.0's are taken to be the same, untried).
void hold_time() {
    static float held = 0;
    static bool logged = false;
    uint64_t gm = 0;
    float a = 0, b = 0;
    if (!g_game_man || !peek(g_main + g_game_man, gm) || !peek(gm + 0x3df0, a) || !peek(gm + 0x4698, b) ||
        !std::isfinite(a) || a != b || a <= 0.0f || a > 36000.0f) {
        held = 0;
        return;
    }
    if (held <= 0.0f || a > held || a < held - 5.0f) {
        held = a;
        if (!logged) printf("[re6 cheats] the clock is held from %.1f s (sGameMan %#lx)\n", a, (unsigned long)gm);
        logged = true;
        fflush(stdout);
        return;
    }
    if (a < held) {
        uint32_t bits;
        memcpy(&bits, &held, 4);
        cheat_write(gm + 0x3df0, bits, 4);
        cheat_write(gm + 0x4698, bits, 4);
    }
}

void loop() {
    int tick = 0;
    bool health = false, stamina = false, ammo = false, time = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (tick++ % 10 == 0) {  // the switches, once a second
            apply_patches();
            health = ini::on("re6_cheat_health");
            stamina = ini::on("re6_cheat_stamina");
            ammo = ini::on("re6_cheat_ammo");
            time = ini::on("re6_cheat_time");
        }
        if (health || stamina || ammo) apply_values(health, stamina, ammo);
        if (time) hold_time();
    }
}

}  // namespace

void start_re6_cheats(const NnsdkHost& host) {
    const Re6Version* ver = re6_version(host);
    if (!ver) return;
    g_main = reinterpret_cast<uint64_t>(host.main_base);
    g_game_man = ver->game_man;
    for (CodePatch& p : g_patches) {
        p.offset = ver->*p.site;
        const uint32_t now = *reinterpret_cast<const uint32_t*>(g_main + p.offset);
        if (now != p.expected && now != p.value) {  // (not the instruction it should be: leave this one alone)
            printf("[re6 cheats] %s: main+%#x is %08x, not %08x: unavailable\n", p.name, p.offset, now, p.expected);
            p.offset = 0;
        }
    }
    static std::once_flag once;
    std::call_once(once, [] { std::thread(loop).detach(); });
}

}  // namespace nnsdk
