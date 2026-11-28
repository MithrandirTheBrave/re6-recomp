// DEBUG: a sampling profiler of our own for one thread (the executor, NvnSubmit), where simpleperf can't run (Lenovo's
// ZUI refuses perf_event_open even to the shell). <data>/sample_executor (the file's contents: the thread's name, default
// NvnSubmit; checked every second) -> for 6 s, SIGPROF to that thread every 1 ms; the handler keeps the pc and up to 7
// return addresses along the frame-pointer chain. Then <data>/samples.txt: every sample as module+offset (symbolized on
// the Mac with llvm-symbolizer against the build's libnnsdk.so / the driver's .so), and the file is deleted.

#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace nnsdk {
namespace {

constexpr int kDepth = 8;
constexpr int kMaxSamples = 8000;

struct Sample {
    uintptr_t pc[kDepth];
};

Sample g_samples[kMaxSamples];
std::atomic<int> g_count{0};
std::atomic<bool> g_on{false};

void on_prof(int, siginfo_t*, void* context) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const int i = g_count.fetch_add(1, std::memory_order_relaxed);
    if (i >= kMaxSamples) return;
    auto* uc = static_cast<ucontext_t*>(context);
    Sample& s = g_samples[i];
    memset(&s, 0, sizeof s);
    s.pc[0] = uc->uc_mcontext.pc;
    s.pc[1] = uc->uc_mcontext.regs[30];  // lr (a leaf function's caller)
    uintptr_t fp = uc->uc_mcontext.regs[29];
    const uintptr_t sp = uc->uc_mcontext.sp;
    for (int d = 2; d < kDepth; d++) {
        if (!fp || (fp & 7) || fp < sp || fp > sp + (8u << 20)) break;  // within 8 MB above the stack pointer
        const auto* frame = reinterpret_cast<const uintptr_t*>(fp);
        s.pc[d] = frame[1];
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
}

int find_thread(const std::string& name) {
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return 0;
    int tid = 0;
    while (dirent* e = readdir(dir)) {
        if (e->d_name[0] == '.') continue;
        char path[64], comm[32] = {};
        snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
        if (FILE* f = fopen(path, "r")) {
            if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0;
            fclose(f);
        }
        if (name == comm) {
            tid = atoi(e->d_name);
            break;
        }
    }
    closedir(dir);
    return tid;
}

std::string where(uintptr_t a) {
    Dl_info info{};
    char b[256];
    if (a && dladdr(reinterpret_cast<void*>(a), &info) && info.dli_fname) {
        const char* base = strrchr(info.dli_fname, '/');
        snprintf(b, sizeof b, "%s+%#lx", base ? base + 1 : info.dli_fname,
                 static_cast<unsigned long>(a - reinterpret_cast<uintptr_t>(info.dli_fbase)));
        return b;
    }
    snprintf(b, sizeof b, "?%#lx", static_cast<unsigned long>(a));
    return b;
}

void loop() {
    const char* data = getenv("NIER_DATA");
    const std::string dir = data ? data : ".", flag = dir + "/sample_executor";
    struct sigaction sa{};
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    for (;;) {
        sleep(1);
        if (access(flag.c_str(), F_OK) != 0) continue;
        std::string name = "NvnSubmit";
        if (FILE* f = fopen(flag.c_str(), "r")) {
            char b[32] = {};
            if (fgets(b, sizeof b, f)) b[strcspn(b, "\r\n")] = 0;
            if (b[0]) name = b;
            fclose(f);
        }
        unlink(flag.c_str());
        // (a number: that thread id; the game's main thread shares its name with Android's own threads)
        const int tid = !name.empty() && name.find_first_not_of("0123456789") == std::string::npos ? atoi(name.c_str())
                                                                                                    : find_thread(name);
        if (!tid) {
            printf("[sampler] no thread '%s'\n", name.c_str());
            continue;
        }
        g_count = 0;
        g_on = true;
        const pid_t pid = getpid();
        timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int k = 0; k < 6000 && g_count.load() < kMaxSamples; k++) {
            syscall(SYS_tgkill, pid, tid, SIGPROF);
            usleep(1000);
        }
        g_on = false;
        usleep(20000);
        const int n = std::min(g_count.load(), kMaxSamples);
        // Each sample on a line: its frames as module+offset, innermost first.
        if (FILE* f = fopen((dir + "/samples.txt").c_str(), "w")) {
            fprintf(f, "# thread %s (%d), %d samples\n", name.c_str(), tid, n);
            std::map<uintptr_t, std::string> names;
            for (int i = 0; i < n; i++) {
                for (int d = 0; d < kDepth && g_samples[i].pc[d]; d++) {
                    const uintptr_t a = g_samples[i].pc[d];
                    auto it = names.find(a);
                    if (it == names.end()) it = names.emplace(a, where(a)).first;
                    fprintf(f, "%s%s", d ? " " : "", it->second.c_str());
                }
                fputc('\n', f);
            }
            fclose(f);
        }
        printf("[sampler] %d samples of '%s' (%d) in %s/samples.txt\n", n, name.c_str(), tid, dir.c_str());
    }
}

}  // namespace

void start_sampler() { std::thread(loop).detach(); }

}  // namespace nnsdk
