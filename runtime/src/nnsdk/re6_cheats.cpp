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
uint32_t* re6_code_near(const NnsdkHost& host, uintptr_t site);  // re6_display.cpp
bool re6_code_seal(uint32_t* t, size_t words);
void post_notice(const std::string& english, const std::string& chinese);  // re6_enemies.cpp

namespace {

// The switches, one bit each in the SETTINGS frame of local play (ldn.cpp): a player in someone else's network plays
// with the host's (g_host_cheats), and with their own again once out of it.
struct Switch {
    const char* name;  // in mhr.ini
    const char* english;
    const char* chinese;
};
constexpr Switch kSwitches[] = {
    {"re6_cheat_ammo", "Unlimited ammo", "无限弹药"},
    {"re6_cheat_rapid", "Rapid fire", "快速射击"},
    {"re6_cheat_onehit", "One-hit kills", "一击必杀"},
    {"re6_cheat_health", "Unlimited health", "无限生命"},
    {"re6_cheat_stamina", "Unlimited stamina", "无限体力"},
    {"re6_cheat_nograb", "Enemies can't grab", "敌人不会抓人"},
    {"re6_cheat_time", "Clock doesn't run down", "倒计时不减少"},
};
constexpr int kSwitchCount = sizeof kSwitches / sizeof kSwitches[0];

int bit_of(const char* name) {
    for (int k = 0; k < kSwitchCount; ++k)
        if (strcmp(kSwitches[k].name, name) == 0) return 1 << k;
    return 0;
}

// The host's switches while this device is in its network (ldn.cpp, the SETTINGS frame), -1 when not
std::atomic<int> g_host_cheats{-1};

int own_bits() {
    int bits = 0;
    for (int k = 0; k < kSwitchCount; ++k)
        if (ini::on(kSwitches[k].name)) bits |= 1 << k;
    return bits;
}

// The switches in force now: the host's in its network, else this device's own (mhr.ini)
int bits_now() {
    const int host = g_host_cheats.load();
    return host >= 0 ? host : own_bits();
}

// "Unlimited ammo, rapid fire" / "无限弹药、快速射击" ("none" / "无" for none)
void names_of(int bits, std::string& english, std::string& chinese) {
    english.clear(), chinese.clear();
    for (int k = 0; k < kSwitchCount; ++k) {
        if (!(bits & 1 << k)) continue;
        english += english.empty() ? kSwitches[k].english : std::string(", ") + kSwitches[k].english;
        chinese += chinese.empty() ? kSwitches[k].chinese : std::string("、") + kSwitches[k].chinese;
    }
    if (english.empty()) english = "none", chinese = "无";
}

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
    // One-hit kills: see install_one_hit (the jump to our instructions is set there; this site is moved there too)
    {"re6_cheat_onehit", &Re6Version::one_hit, 0x1a89b101, 0},
};

uint64_t g_main = 0;
uint32_t g_game_man = 0;  // where sGameMan's instance pointer is, in main (re6_version.h)

// ---- One-hit kills ----
// The way the PC version's tables do it (SteveAndrew's on FearLess Revolution hooks the damage subtraction and tells
// the player apart), not the Switch code's: that one (1.0.0 main+0x970cc8, the "1p all enermy hit kill" b.ge made a
// nop) skipped "health still 1 or more: alive" after any damage at all, 0 too, to anyone; so a body brushing an enemy
// sent it down the dying path, and so did every hit on a character the game keeps alive for a scene (it set their
// health to 1 at once). Fighting Simmons (2026-12-01, 1.0.2) the game crashed tearing a unit down (main+0x101f08c,
// a part's vtable gone): most likely parts of his killed by touches the story never meant to kill.
// The game's damage function (1.0.0 main+0x970bf0, 1.0.2 +0x972750) clamps the damage to an s16 (csel w1, w8, w9, lt
// at one_hit - 0x70) and hands it to the character's vtable+0x178, which takes it off +0x1368; then health under 1
// goes to the dying path, which asks vtable+0x1e8 whether it may die and checks +0x42e2, +0x42e3 and main+0x974290:
// if not, health is set to 1 (as with any overkill on a boss the story keeps alive). Ours goes right after that csel:
// damage above 0 to a character whose class isn't a player's becomes 32767, and all the rest is the game's own.
// The players' classes (vtables: one per character) are learnt from the player units on sUnit's lines (re6_players:
// this device's player, the partner, the other players in co-op), ten times a second; one-hit kills stay off until
// one is known. x8, x9 are free there (the next instructions load x8 and call).
constexpr int kPlayerClasses = 16;
alignas(8) uint64_t g_player_vts[kPlayerClasses] = {};
std::atomic<int> g_player_vt_count{0};

template <class T> bool peek(uint64_t addr, T& out);

void learn_players() {
    static std::vector<uint64_t> players;
    re6_players(players);
    for (uint64_t pl : players) {
        uint64_t vt = 0;
        if (!peek(pl, vt) || vt < g_main) continue;
        const int n = g_player_vt_count.load(std::memory_order_relaxed);
        bool known = false;
        for (int k = 0; k < n && !known; ++k) known = g_player_vts[k] == vt;
        if (known || n >= kPlayerClasses) continue;
        __atomic_store_n(&g_player_vts[n], vt, __ATOMIC_RELEASE);
        g_player_vt_count.store(n + 1, std::memory_order_release);
        printf("[re6 cheats] a player's class: vtable main+%#llx\n", static_cast<unsigned long long>(vt - g_main));
        fflush(stdout);
    }
}

// Our instructions for one-hit kills, near main; the jump to them (or 0 if they can't be made)
uint32_t one_hit_jump(const NnsdkHost& host, uint64_t site) {
    uint32_t* t = re6_code_near(host, site);
    if (!t) return 0;
    static const uint32_t code[12] = {
        0x1a89b101,  //  0: csel w1, w8, w9, lt   (the game's: the damage, as an s16)
        0x7100003f,  //  1: cmp  w1, #0
        0x5400014d,  //  2: b.le 12               (no damage, or healing: as it is)
        0x58000170,  //  3: ldr  x16, [t+14]      (the players' classes)
        0xf9400271,  //  4: ldr  x17, [x19]       (this character's)
        0x52800209,  //  5: mov  w9, #16
        0xf8408608,  //  6: ldr  x8, [x16], #8
        0xeb11011f,  //  7: cmp  x8, x17
        0x54000080,  //  8: b.eq 12               (a player: as it is)
        0x71000529,  //  9: subs w9, w9, #1
        0x54ffff81,  // 10: b.ne 6
        0x528fffe1,  // 11: mov  w1, #0x7fff      (anyone else: lethal)
    };
    memcpy(t, code, sizeof code);
    const auto at = [&](int i) { return reinterpret_cast<uint64_t>(t + i); };
    const auto branch = [](uint64_t from, uint64_t to) {
        return 0x14000000u | (uint32_t((int64_t(to) - int64_t(from)) >> 2) & 0x3ffffff);
    };
    t[12] = branch(at(12), site + 4);  // 12: b back
    t[13] = 0xd503201f;                // 13: nop
    const uint64_t vts = reinterpret_cast<uint64_t>(g_player_vts);
    memcpy(&t[14], &vts, 8);           // 14: the table's address
    if (!re6_code_seal(t, 16)) return 0;
    return branch(site, at(0));
}

template <class T> bool peek(uint64_t addr, T& out) {  // (a unit freed meanwhile reads as nothing, no crash)
    if (addr < 0x10000) return false;
    iovec local{&out, sizeof out}, remote{reinterpret_cast<void*>(addr), sizeof out};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(sizeof out);
}

void apply_patches(int bits) {
    for (CodePatch& p : g_patches) {
        const bool want = (bits & bit_of(p.name)) != 0;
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
            int bits = bits_now();
            // (one-hit kills only once the players' classes are known: else they would die at the first hit too)
            if (g_player_vt_count == 0) bits &= ~bit_of("re6_cheat_onehit");
            apply_patches(bits);
            health = bits & bit_of("re6_cheat_health");
            stamina = bits & bit_of("re6_cheat_stamina");
            ammo = bits & bit_of("re6_cheat_ammo");
            time = bits & bit_of("re6_cheat_time");
        }
        learn_players();
        if (health || stamina || ammo) apply_values(health, stamina, ammo);
        if (time) hold_time();
    }
}

}  // namespace

// For ldn.cpp: this device's own switches (what a host sends to the players who join it)
int re6_cheats_own() { return own_bits(); }

// The cheats as a sentence for the host's message when someone joins ("" when none are on)
std::string re6_cheats_names(int bits, bool chinese) {
    if (!bits) return {};
    std::string english, zh;
    names_of(bits, english, zh);
    return chinese ? zh : english;
}

// From ldn.cpp: the host's switches while in its network (its SETTINGS frame, sent when joining and whenever the host
// changes them), -1 when out of it. The player is told what changed: on joining (when the host's differ from theirs),
// when the host changes them, and on leaving (back to their own, when those differ).
void re6_cheats_set_host(int bits) {
    const int m = bits >= 0 ? bits & ((1 << kSwitchCount) - 1) : -1;
    const int was = g_host_cheats.exchange(m);
    if (m == was) return;
    const int own = own_bits();
    std::string english, chinese;
    if (m >= 0) {
        names_of(m, english, chinese);
        if (was < 0 && m == own) return;  // (joined with the same: nothing to say)
        post_notice("Cheats follow the host: " + english + (was < 0 ? " (yours are set aside until you leave)" : ""),
                    "作弊已跟随主机：" + chinese + (was < 0 ? "（离开前不使用你自己的作弊设置）" : ""));
    } else if (was != own) {
        names_of(own, english, chinese);
        post_notice("Left the host: cheats back to your own (" + english + ")",
                    "已离开主机：作弊恢复为你自己的设置（" + chinese + "）");
    }
}

void start_re6_cheats(const NnsdkHost& host) {
    const Re6Version* ver = re6_version(host);
    if (!ver) return;
    g_main = reinterpret_cast<uint64_t>(host.main_base);
    g_game_man = ver->game_man;
    for (CodePatch& p : g_patches) {
        p.offset = ver->*p.site;
        if (strcmp(p.name, "re6_cheat_onehit") == 0) {  // (the damage's clamp, 0x70 before the old site)
            p.offset -= 0x70;
            const uint32_t now = *reinterpret_cast<const uint32_t*>(g_main + p.offset);
            p.value = now == p.expected ? one_hit_jump(host, g_main + p.offset) : 0;
            if (!p.value) {
                printf("[re6 cheats] %s: main+%#x is %08x, or no memory near main: unavailable\n", p.name, p.offset,
                       now);
                p.offset = 0;
                continue;
            }
        }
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
