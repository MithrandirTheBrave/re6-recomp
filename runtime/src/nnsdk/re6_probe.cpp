// DEBUG: how often the game calls some of its functions. <data>/call_probes lists offsets in main (hex, one per line);
// once it appears, each function's entry gets a jump to a small trampoline of ours that counts the call, runs the four
// instructions it replaced and jumps back. Once a second the log says "[probe] main+0x...: N calls/s" for each one.
// Only for functions whose first four instructions don't depend on where they are (no branches, adr/adrp, literal
// loads); others are refused. x16/x17 are free at a function's entry (AAPCS64's scratch registers between calls).
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "nnsdk/host.h"

namespace nnsdk {
bool cheat_write(uint64_t addr, uint64_t value, size_t n);  // cheats.cpp

namespace {

struct Probe {
    uint64_t offset = 0;
    std::atomic<uint64_t> count{0};
    uint64_t last = 0;
};
Probe g_probes[16];
int g_probe_count = 0;

bool position_dependent(uint32_t w) {
    return (w & 0x1f000000) == 0x10000000 ||  // adr, adrp
           (w & 0x7c000000) == 0x14000000 ||  // b, bl
           (w & 0xff000010) == 0x54000000 ||  // b.cond
           (w & 0x7e000000) == 0x34000000 ||  // cbz, cbnz
           (w & 0x7e000000) == 0x36000000 ||  // tbz, tbnz
           (w & 0x3b000000) == 0x18000000;    // ldr (literal)
}

uint32_t ldr_literal_x16(const uint32_t* at, const void* literal) {
    const int64_t delta = reinterpret_cast<const uint8_t*>(literal) - reinterpret_cast<const uint8_t*>(at);
    return 0x58000000u | (static_cast<uint32_t>((delta / 4) & 0x7ffff) << 5) | 16u;
}

bool install(uint64_t main, Probe& p) {
    const uint64_t at = main + p.offset;
    uint32_t original[4];
    memcpy(original, reinterpret_cast<const void*>(at), sizeof original);
    for (uint32_t w : original)
        if (position_dependent(w)) {
            printf("[probe] main+%#llx: its first instructions depend on their address (%08x), not probed\n",
                   static_cast<unsigned long long>(p.offset), w);
            return false;
        }
    void* page = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return false;
    auto* t = static_cast<uint32_t*>(page);
    uint64_t* literals = reinterpret_cast<uint64_t*>(t + 12);  // 8-byte aligned after 12 instructions
    literals[0] = reinterpret_cast<uint64_t>(&p.count);
    literals[1] = at + 16;
    t[0] = ldr_literal_x16(&t[0], &literals[0]);  // ldr x16, =&count
    t[1] = 0xf9400211;                            // ldr x17, [x16]
    t[2] = 0x91000631;                            // add x17, x17, #1
    t[3] = 0xf9000211;                            // str x17, [x16]
    memcpy(&t[4], original, sizeof original);     // the four replaced instructions
    t[8] = ldr_literal_x16(&t[8], &literals[1]);  // ldr x16, =function+16
    t[9] = 0xd61f0200;                            // br x16
    t[10] = t[11] = 0xd503201f;                   // nop (padding)
    __builtin___clear_cache(static_cast<char*>(page), static_cast<char*>(page) + 4096);
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) != 0) return false;
    // The entry: ldr x16, #8; br x16; .quad trampoline. The address first, then the jump over it in one write.
    const uint64_t jump = (uint64_t{0xd61f0200} << 32) | 0x58000050u;
    if (!cheat_write(at + 8, reinterpret_cast<uint64_t>(page), 8) || !cheat_write(at, jump, 8)) return false;
    printf("[probe] main+%#llx: counting calls\n", static_cast<unsigned long long>(p.offset));
    return true;
}

void probe_thread(uint64_t main, std::string data) {
    const std::string list = data + "/call_probes";
    for (;;) {
        sleep(1);
        if (g_probe_count == 0) {
            FILE* f = fopen(list.c_str(), "r");
            if (!f) continue;
            char line[64];
            while (g_probe_count < 16 && fgets(line, sizeof line, f)) {
                const uint64_t off = strtoull(line, nullptr, 16);
                if (!off) continue;
                Probe& p = g_probes[g_probe_count];
                p.offset = off;
                if (install(main, p)) g_probe_count++;
            }
            fclose(f);
            continue;
        }
        for (int k = 0; k < g_probe_count; k++) {
            Probe& p = g_probes[k];
            const uint64_t now = p.count.load(std::memory_order_relaxed);
            printf("[probe] main+%#llx: %llu calls/s (%llu in all)\n", static_cast<unsigned long long>(p.offset),
                   static_cast<unsigned long long>(now - p.last), static_cast<unsigned long long>(now));
            p.last = now;
        }
        fflush(stdout);
    }
}

}  // namespace

void start_re6_probe(const NnsdkHost& host) {
    const char* data = getenv("NIER_DATA");
    if (!host.main_base || !data) return;
    std::thread(probe_thread, reinterpret_cast<uint64_t>(host.main_base), std::string(data)).detach();
}

}  // namespace nnsdk
