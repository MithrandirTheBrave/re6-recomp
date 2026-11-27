#include "loader/crash.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "loader/imports.h"

namespace {

constexpr size_t kAltStack = 256 * 1024;

bool readable(uint64_t addr) {
    // msync falla con ENOMEM si la página no está mapeada.
    return addr && msync(reinterpret_cast<void*>(addr & ~uint64_t{0xFFF}), 4096, MS_ASYNC) == 0;
}

timespec g_start;

double elapsed() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - g_start.tv_sec) + (now.tv_nsec - g_start.tv_nsec) / 1e9;
}

std::atomic<uint64_t> g_watch_page{0};  // DEPURACIÓN: página vigilada por watch_writes

// <datos>/crash.txt, written first thing on a crash with only plain calls (open, snprintf into the stack, write), before
// the full dump to the log: if that dump faults too (or the log never gets drained), what matters is already on disk.
// A fault inside the handler itself comes back in (SA_NODEFER) and is written there as well, then the process exits.
char g_crash_path[512];
std::atomic<int> g_in_handler{0};

void raw_line(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void raw_line(int fd, const char* fmt, ...) {
    if (fd < 0) return;
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) (void)!write(fd, buf, static_cast<size_t>(n < static_cast<int>(sizeof buf) ? n : sizeof buf - 1));
}

// An address as module+offset (dladdr only: no allocation, no demangling)
void raw_addr(int fd, const char* what, uint64_t a) {
    Dl_info info{};
    if (a && dladdr(reinterpret_cast<void*>(a), &info) && info.dli_fname) {
        const char* name = strrchr(info.dli_fname, '/');
        raw_line(fd, "%s %#llx = %s+%#llx\n", what, static_cast<unsigned long long>(a), name ? name + 1 : info.dli_fname,
                 static_cast<unsigned long long>(a - reinterpret_cast<uint64_t>(info.dli_fbase)));
    } else {
        raw_line(fd, "%s %#llx\n", what, static_cast<unsigned long long>(a));
    }
}

int open_crash_file(bool append) {
    if (!g_crash_path[0]) return -1;
    return open(g_crash_path, O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0644);
}

// SIGUSR2 = instantánea del watchdog: se vuelca y el juego sigue. Una escritura vigilada también se
// vuelca y sigue (se desprotege la página y la instrucción se repite). El resto, crash: se vuelca y se sale.
void on_crash(int sig, siginfo_t* info, void* ctx) {
    auto& mc = static_cast<ucontext_t*>(ctx)->uc_mcontext;
    if (g_in_handler.fetch_add(1) > 0) {  // (a fault while dumping one: note it and go)
        const int fd = open_crash_file(true);
        raw_line(fd, "\n--- fallo dentro del manejador: señal %d, dirección %p\n", sig, info ? info->si_addr : nullptr);
        raw_addr(fd, "pc", mc.pc);
        raw_addr(fd, "lr", mc.regs[30]);
        if (fd >= 0) close(fd);
        _exit(128 + sig);
    }
    if (sig != SIGUSR2) {  // (the essentials, first and plainly)
        const int fd = open_crash_file(false);
        char name[17] = "?";
        prctl(PR_GET_NAME, name);
        raw_line(fd, "CRASH a los %.1f s: señal %d (code %d), dirección %p, hilo '%s' (tid %d)\n", elapsed(), sig,
                 info ? info->si_code : 0, info ? info->si_addr : nullptr, name, gettid());
        raw_addr(fd, "pc", mc.pc);
        raw_addr(fd, "lr", mc.regs[30]);
        raw_line(fd, "sp %#llx fp %#llx\n", static_cast<unsigned long long>(mc.sp), static_cast<unsigned long long>(mc.regs[29]));
        for (int r = 0; r < 29; r += 4)
            raw_line(fd, "x%d-%d %016llx %016llx %016llx %016llx\n", r, r + 3, mc.regs[r], mc.regs[r + 1],
                     r + 2 < 29 ? mc.regs[r + 2] : 0ull, r + 3 < 29 ? mc.regs[r + 3] : 0ull);
        uint64_t fp = mc.regs[29];
        for (int depth = 0; depth < 24 && fp && !(fp & 7) && readable(fp); depth++) {
            auto* frame = reinterpret_cast<uint64_t*>(fp);
            if (!frame[1]) break;
            char what[8];
            snprintf(what, sizeof what, "#%d", depth);
            raw_addr(fd, what, frame[1]);
            if (frame[0] <= fp) break;
            fp = frame[0];
        }
        raw_line(fd, "(main en el log: línea \"main en 0x...\")\n");
        if (fd >= 0) close(fd);
    }
    FILE* out = stdout;
    const uint64_t page = reinterpret_cast<uint64_t>(info->si_addr) & ~uint64_t{0xFFF};
    uint64_t expected = page;
    const bool watched = sig == SIGSEGV && page && g_watch_page.compare_exchange_strong(expected, 0);
    if (watched) {
        mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE);
        fprintf(out, "\n=== ACCESO VIGILADO a %p a los %.1f s\n", info->si_addr, elapsed());
    }
    bool snapshot = sig == SIGUSR2 || watched;
    if (sig == SIGUSR2)
        fprintf(out, "\n=== INSTANTÁNEA a los %.1f s\n", elapsed());
    else if (!watched)
        fprintf(out, "\n=== CRASH a los %.1f s: %s, dirección %p\n", elapsed(), strsignal(sig), info->si_addr);
    char thread_name[32] = "?";
    pthread_getname_np(pthread_self(), thread_name, sizeof thread_name);
    fprintf(out, "hilo '%s' (tid %d)\n", thread_name, gettid());
    fprintf(out, "pc %s\nlr %s\n", describe_addr(mc.pc).c_str(), describe_addr(mc.regs[30]).c_str());
    for (int r = 0; r < 29; r++) fprintf(out, "x%-2d %016llx%s", r, mc.regs[r], r % 4 == 3 ? "\n" : "  ");
    fprintf(out, "\nfp  %016llx  sp  %016llx\n", mc.regs[29], mc.sp);
    dump_recent_stubs(out);
    fprintf(out, "Backtrace (cadena de x29):\n");
    uint64_t fp = mc.regs[29];
    for (int depth = 0; depth < 24 && fp && !(fp & 7) && readable(fp); depth++) {
        auto* frame = reinterpret_cast<uint64_t*>(fp);
        if (!frame[1]) break;
        fprintf(out, "  #%-2d %s\n", depth, describe_addr(frame[1]).c_str());
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    fflush(out);
    g_in_handler.fetch_sub(1);
    if (!snapshot) {
        if (g_crash_log_drain) g_crash_log_drain();
        _exit(128 + sig);
    }
}

}  // namespace

void (*g_crash_log_drain)() = nullptr;

void install_thread_altstack() {
    stack_t ss{};
    ss.ss_sp = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ss.ss_size = kAltStack;
    sigaltstack(&ss, nullptr);
}

void watch_writes(uint64_t addr) {
    const uint64_t page = addr & ~uint64_t{0xFFF};
    if (mprotect(reinterpret_cast<void*>(page), 4096, PROT_NONE) == 0) {  // lecturas y escrituras
        g_watch_page = page;
        fprintf(stdout, "vigilando escrituras en la página %#llx\n", static_cast<unsigned long long>(page));
    } else {
        fprintf(stdout, "no puedo vigilar %#llx\n", static_cast<unsigned long long>(page));
    }
}

void install_crash_handler() {
    clock_gettime(CLOCK_MONOTONIC, &g_start);
    if (const char* data = getenv("NIER_DATA")) snprintf(g_crash_path, sizeof g_crash_path, "%s/crash.txt", data);
    install_thread_altstack();
    struct sigaction sa{};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;  // (NODEFER: a fault in the handler comes back in, see g_in_handler)
    sigemptyset(&sa.sa_mask);
    // SIGUSR1 no sirve para el watchdog: en una app ART lo tiene bloqueado en todos los hilos.
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT, SIGUSR2}) sigaction(sig, &sa, nullptr);
}
