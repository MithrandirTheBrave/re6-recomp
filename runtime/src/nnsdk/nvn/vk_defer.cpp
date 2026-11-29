// Threaded recording of the executor's command buffer (see vk_defer.h).

#include "nnsdk/nvn/vk_defer.h"

#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

#include "nnsdk/nvn/flags.h"

namespace nvn::vk_defer {
namespace {

// ---- the driver's functions (the real ones) ----
struct Real {
    PFN_vkCmdBeginRenderPass BeginRenderPass;
    PFN_vkCmdEndRenderPass EndRenderPass;
    PFN_vkCmdBindDescriptorSets BindDescriptorSets;
    PFN_vkCmdBindIndexBuffer BindIndexBuffer;
    PFN_vkCmdBindPipeline BindPipeline;
    PFN_vkCmdBindVertexBuffers BindVertexBuffers;
    PFN_vkCmdBlitImage BlitImage;
    PFN_vkCmdClearAttachments ClearAttachments;
    PFN_vkCmdClearColorImage ClearColorImage;
    PFN_vkCmdClearDepthStencilImage ClearDepthStencilImage;
    PFN_vkCmdCopyBuffer CopyBuffer;
    PFN_vkCmdCopyBufferToImage CopyBufferToImage;
    PFN_vkCmdCopyImage CopyImage;
    PFN_vkCmdCopyImageToBuffer CopyImageToBuffer;
    PFN_vkCmdDispatch Dispatch;
    PFN_vkCmdDispatchIndirect DispatchIndirect;
    PFN_vkCmdDraw Draw;
    PFN_vkCmdDrawIndexed DrawIndexed;
    PFN_vkCmdDrawIndexedIndirect DrawIndexedIndirect;
    PFN_vkCmdDrawIndirect DrawIndirect;
    PFN_vkCmdDrawIndexedIndirectCountKHR DrawIndexedIndirectCount;
    PFN_vkCmdDrawIndirectCountKHR DrawIndirectCount;
    PFN_vkCmdFillBuffer FillBuffer;
    PFN_vkCmdPipelineBarrier PipelineBarrier;
    PFN_vkCmdPushConstants PushConstants;
    PFN_vkCmdResetQueryPool ResetQueryPool;
    PFN_vkCmdSetBlendConstants SetBlendConstants;
    PFN_vkCmdSetCullModeEXT SetCullMode;
    PFN_vkCmdSetDepthBias SetDepthBias;
    PFN_vkCmdSetDepthCompareOpEXT SetDepthCompareOp;
    PFN_vkCmdSetDepthTestEnableEXT SetDepthTestEnable;
    PFN_vkCmdSetDepthWriteEnableEXT SetDepthWriteEnable;
    PFN_vkCmdSetFrontFaceEXT SetFrontFace;
    PFN_vkCmdSetScissor SetScissor;
    PFN_vkCmdSetStencilCompareMask SetStencilCompareMask;
    PFN_vkCmdSetStencilOpEXT SetStencilOp;
    PFN_vkCmdSetStencilReference SetStencilReference;
    PFN_vkCmdSetStencilTestEnableEXT SetStencilTestEnable;
    PFN_vkCmdSetStencilWriteMask SetStencilWriteMask;
    PFN_vkCmdSetVertexInputEXT SetVertexInput;
    PFN_vkCmdSetViewport SetViewport;
    PFN_vkCmdWriteTimestamp WriteTimestamp;
};
Real R{};

// ---- the queue: nodes (a run function and its captured arguments) in chunks, the arrays in a data arena ----
struct Node {
    void (*run)(Node*);  // null: the rest of this chunk is empty, go on to the next
    uint32_t size;
    uint32_t pad;
};
constexpr size_t kChunk = 256 * 1024, kMaxChunks = 4096, kData = 256 * 1024;

struct Queue {
    std::atomic<VkCommandBuffer> cmd{VK_NULL_HANDLE};  // the one being recorded (null: none, every call goes through)
    std::atomic_flag lock = ATOMIC_FLAG_INIT;          // writers (the executor's thread, or another under its mutex)
    uint8_t* chunks[kMaxChunks] = {};
    size_t chunk_count = 0;
    // writer
    size_t w_chunk = 0, w_offset = 0;
    std::vector<std::unique_ptr<uint8_t[]>> data;
    size_t d_block = 0, d_offset = 0;
    std::atomic<uint64_t> written{0};
    uint64_t notified = 0;
    // reader (whoever holds `reading`: the replay thread, or finish for the last few calls)
    size_t r_chunk = 0, r_offset = 0;
    std::atomic<uint64_t> done{0};
    std::atomic_flag reading = ATOMIC_FLAG_INIT;
    std::mutex m;
    std::condition_variable work, idle;
    bool sleeping = false;
    std::atomic<bool> waiting{false};  // finish is waiting for the replay to catch up (spin mode)
    std::atomic<bool> spin{false};     // <data>/record_spin, read at each start: the replay thread never naps
};
Queue Q;

// How the replay thread waits for calls. It makes them three or four times faster than the executor queues them, so it
// is out of work most of the time. It used to spin on sched_yield for the next one: a whole core busy, more than half
// of it in the kernel (RE6's Mercenaries on an Odin 2, 5000 draws a frame, 2026-11-29: 43 % user and 54 % kernel). Now
// it naps kNapNs and takes what has gathered, and finish makes the last few calls itself instead of waking it and
// waiting (a nap's worth at most). <data>/record_spin: the old way, to compare.
constexpr long kNapNs = 100'000;
void nap() {
    timespec t{0, kNapNs};
    clock_nanosleep(CLOCK_MONOTONIC, 0, &t, nullptr);
}
void relax() {
#if defined(__aarch64__)
    __asm__ __volatile__("isb");
#endif
}

// Makes the queued calls up to what is written now; with `reading` held
void drain() {
    uint64_t done = Q.done.load(std::memory_order_relaxed);
    const uint64_t until = Q.written.load(std::memory_order_acquire);
    while (done < until) {
        Node* n = reinterpret_cast<Node*>(Q.chunks[Q.r_chunk] + Q.r_offset);
        if (!n->run) {
            Q.r_chunk++;
            Q.r_offset = 0;
            continue;
        }
        n->run(n);
        Q.r_offset += n->size;
        done++;
    }
    Q.done.store(done, std::memory_order_release);
}

void spin_lock() {
    while (Q.lock.test_and_set(std::memory_order_acquire)) {}
}
void spin_unlock() { Q.lock.clear(std::memory_order_release); }

uint8_t* chunk(size_t i) {
    if (i >= kMaxChunks) return nullptr;
    if (!Q.chunks[i]) {
        Q.chunks[i] = static_cast<uint8_t*>(aligned_alloc(16, kChunk));
        if (i >= Q.chunk_count) Q.chunk_count = i + 1;
    }
    return Q.chunks[i];
}

// Room for a copy of an array, kept until finish (the arena is emptied there)
void* data_alloc(size_t size) {
    size = (size + 15) & ~size_t{15};
    if (size > kData) return nullptr;
    if (Q.data.empty() || Q.d_offset + size > kData) {
        if (!Q.data.empty()) Q.d_block++, Q.d_offset = 0;
        if (Q.d_block >= Q.data.size()) Q.data.emplace_back(new uint8_t[kData]);
    }
    void* p = Q.data[Q.d_block].get() + Q.d_offset;
    Q.d_offset += size;
    return p;
}

template <class T>
const T* copy(const T* p, uint32_t n) {
    if (!p || !n) return p;
    void* d = data_alloc(sizeof(T) * n);
    if (!d) return p;  // (never: no array here is that big)
    memcpy(d, p, sizeof(T) * n);
    return static_cast<const T*>(d);
}

void wake_reader() {
    std::lock_guard g(Q.m);
    if (Q.sleeping) Q.work.notify_one();
}

// Queues f (a lambda that makes the real call); called with the spin lock held
template <class F>
void push(F&& f) {
    using L = std::decay_t<F>;
    static_assert(std::is_trivially_destructible_v<L>, "captured arguments must be plain values");
    const size_t need = (sizeof(Node) + sizeof(L) + 15) & ~size_t{15};
    uint8_t* c = chunk(Q.w_chunk);
    if (Q.w_offset + need + sizeof(Node) > kChunk) {  // (always room for the end marker)
        reinterpret_cast<Node*>(c + Q.w_offset)->run = nullptr;
        Q.w_chunk++;
        Q.w_offset = 0;
        c = chunk(Q.w_chunk);
    }
    Node* n = reinterpret_cast<Node*>(c + Q.w_offset);
    new (n + 1) L(std::forward<F>(f));
    n->size = static_cast<uint32_t>(need);
    n->run = [](Node* m) { (*reinterpret_cast<L*>(m + 1))(); };
    Q.w_offset += need;
    const uint64_t w = Q.written.fetch_add(1, std::memory_order_release) + 1;
    if (Q.spin.load(std::memory_order_relaxed) && w - Q.notified >= 48) {  // (napping, the replay thread looks by itself)
        Q.notified = w;
        wake_reader();
    }
}

bool deferred(VkCommandBuffer cmd) { return cmd && cmd == Q.cmd.load(std::memory_order_relaxed); }

// Queues a call when cmd is the deferred one, else makes it now
#define DEFER(cmd, real_call, ...)                 \
    do {                                           \
        if (!deferred(cmd)) {                      \
            real_call;                             \
            return;                                \
        }                                          \
        spin_lock();                               \
        __VA_ARGS__                                \
        spin_unlock();                             \
    } while (0)

// ---- the replay thread ----
void replay_loop() {
    pthread_setname_np(pthread_self(), "NvnRecord");
    // On the fastest cores, beside NvnSubmit, when there are two or more of them (the two prime cores of a Snapdragon 8
    // Elite). With one fastest core (1 prime + 4 performance + 3 small: a Snapdragon 8 Gen 2), not on it: Android puts
    // NvnSubmit, the busier of the two, there, and with this thread tied to the same core they took turns on it (RE6's
    // Mercenaries on an Odin 2, 5000 draws a frame, 2026-11-29: NvnSubmit 77 % and this one 46 % of one core; 4.8 us of
    // executor a draw, 4.3 with this thread on the four performance cores and NvnSubmit alone on the prime). So then:
    // the next cores down, if they aren't the slowest ones.
    {
        long best = 0, lowest = 0, next = 0;
        cpu_set_t fastest, second;
        CPU_ZERO(&fastest);
        CPU_ZERO(&second);
        const int n = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
        std::vector<long> freq(n, 0);
        for (int i = 0; i < n; i++) {
            char path[96];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
            if (FILE* f = fopen(path, "r")) {
                if (fscanf(f, "%ld", &freq[i]) != 1) freq[i] = 0;
                fclose(f);
            }
            best = std::max(best, freq[i]);
            if (freq[i] && (!lowest || freq[i] < lowest)) lowest = freq[i];
        }
        for (int i = 0; i < n; i++)
            if (freq[i] < best && freq[i] > lowest) next = std::max(next, freq[i]);
        for (int i = 0; i < n; i++) {
            if (best && freq[i] == best) CPU_SET(i, &fastest);
            if (next && freq[i] == next) CPU_SET(i, &second);
        }
        const cpu_set_t& mine = CPU_COUNT(&fastest) == 1 && CPU_COUNT(&second) >= 2 ? second : fastest;
        if (CPU_COUNT(&mine) > 0) sched_setaffinity(0, sizeof mine, &mine);
    }
    prctl(PR_SET_TIMERSLACK, 10'000ul);  // (the naps: 100 us, not 100 to 150)
    for (;;) {
        if (!Q.spin.load(std::memory_order_acquire)) {
            if (Q.written.load(std::memory_order_acquire) == Q.done.load(std::memory_order_acquire)) {
                if (Q.cmd.load(std::memory_order_acquire)) {  // being recorded: more calls are coming
                    nap();
                    continue;
                }
                std::unique_lock g(Q.m);  // nothing being recorded: until the next start
                Q.sleeping = true;
                Q.work.wait(g, [&] {
                    return Q.cmd.load(std::memory_order_acquire) ||
                           Q.written.load(std::memory_order_acquire) != Q.done.load(std::memory_order_acquire);
                });
                Q.sleeping = false;
                continue;
            }
            if (Q.reading.test_and_set(std::memory_order_acquire)) {  // finish is making the last ones
                nap();
                continue;
            }
            drain();
            Q.reading.clear(std::memory_order_release);
            continue;
        }
        // Spin mode. Wait for work (spin a little first: the writer is usually just ahead)
        uint64_t done = Q.done.load(std::memory_order_relaxed);
        for (int spin = 0; spin < 200 && Q.written.load(std::memory_order_acquire) == done; spin++) sched_yield();
        if (Q.written.load(std::memory_order_acquire) == done) {
            std::unique_lock g(Q.m);
            Q.sleeping = true;
            Q.idle.notify_all();
            Q.work.wait(g, [&] {
                return !Q.spin.load(std::memory_order_acquire) ||
                       Q.written.load(std::memory_order_acquire) != Q.done.load(std::memory_order_relaxed);
            });
            Q.sleeping = false;
            continue;
        }
        while (Q.reading.test_and_set(std::memory_order_acquire)) relax();
        drain();
        Q.reading.clear(std::memory_order_release);
        if (Q.waiting.load(std::memory_order_acquire)) {
            std::lock_guard g(Q.m);
            Q.idle.notify_all();
        }
    }
}

std::atomic<bool> g_installed{false};

// ---- the wrappers (the driver's signatures) ----
void VKAPI_PTR w_BeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo* b, VkSubpassContents s) {
    DEFER(c, R.BeginRenderPass(c, b, s), {
        VkRenderPassBeginInfo i = *b;
        i.pClearValues = copy(b->pClearValues, b->clearValueCount);
        push([=] { R.BeginRenderPass(c, &i, s); });
    });
}
void VKAPI_PTR w_EndRenderPass(VkCommandBuffer c) { DEFER(c, R.EndRenderPass(c), push([=] { R.EndRenderPass(c); });); }
void VKAPI_PTR w_BindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                    const VkDescriptorSet* sets, uint32_t dn, const uint32_t* dyn) {
    DEFER(c, R.BindDescriptorSets(c, bp, l, first, n, sets, dn, dyn), {
        const VkDescriptorSet* s = copy(sets, n);
        const uint32_t* d = copy(dyn, dn);
        push([=] { R.BindDescriptorSets(c, bp, l, first, n, s, dn, d); });
    });
}
void VKAPI_PTR w_BindIndexBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    DEFER(c, R.BindIndexBuffer(c, b, o, t), push([=] { R.BindIndexBuffer(c, b, o, t); }););
}
void VKAPI_PTR w_BindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) {
    DEFER(c, R.BindPipeline(c, bp, p), push([=] { R.BindPipeline(c, bp, p); }););
}
void VKAPI_PTR w_BindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    DEFER(c, R.BindVertexBuffers(c, first, n, b, o), {
        const VkBuffer* bb = copy(b, n);
        const VkDeviceSize* oo = copy(o, n);
        push([=] { R.BindVertexBuffers(c, first, n, bb, oo); });
    });
}
void VKAPI_PTR w_BlitImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                           const VkImageBlit* r, VkFilter f) {
    DEFER(c, R.BlitImage(c, s, sl, d, dl, n, r, f), {
        const VkImageBlit* rr = copy(r, n);
        push([=] { R.BlitImage(c, s, sl, d, dl, n, rr, f); });
    });
}
void VKAPI_PTR w_ClearAttachments(VkCommandBuffer c, uint32_t n, const VkClearAttachment* a, uint32_t rn, const VkClearRect* r) {
    DEFER(c, R.ClearAttachments(c, n, a, rn, r), {
        const VkClearAttachment* aa = copy(a, n);
        const VkClearRect* rr = copy(r, rn);
        push([=] { R.ClearAttachments(c, n, aa, rn, rr); });
    });
}
void VKAPI_PTR w_ClearColorImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t n,
                                 const VkImageSubresourceRange* r) {
    DEFER(c, R.ClearColorImage(c, i, l, v, n, r), {
        const VkClearColorValue* vv = copy(v, 1);
        const VkImageSubresourceRange* rr = copy(r, n);
        push([=] { R.ClearColorImage(c, i, l, vv, n, rr); });
    });
}
void VKAPI_PTR w_ClearDepthStencilImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* v,
                                        uint32_t n, const VkImageSubresourceRange* r) {
    DEFER(c, R.ClearDepthStencilImage(c, i, l, v, n, r), {
        const VkClearDepthStencilValue* vv = copy(v, 1);
        const VkImageSubresourceRange* rr = copy(r, n);
        push([=] { R.ClearDepthStencilImage(c, i, l, vv, n, rr); });
    });
}
void VKAPI_PTR w_CopyBuffer(VkCommandBuffer c, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* r) {
    DEFER(c, R.CopyBuffer(c, s, d, n, r), {
        const VkBufferCopy* rr = copy(r, n);
        push([=] { R.CopyBuffer(c, s, d, n, rr); });
    });
}
void VKAPI_PTR w_CopyBufferToImage(VkCommandBuffer c, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n,
                                   const VkBufferImageCopy* r) {
    DEFER(c, R.CopyBufferToImage(c, s, d, l, n, r), {
        const VkBufferImageCopy* rr = copy(r, n);
        push([=] { R.CopyBufferToImage(c, s, d, l, n, rr); });
    });
}
void VKAPI_PTR w_CopyImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                           const VkImageCopy* r) {
    DEFER(c, R.CopyImage(c, s, sl, d, dl, n, r), {
        const VkImageCopy* rr = copy(r, n);
        push([=] { R.CopyImage(c, s, sl, d, dl, n, rr); });
    });
}
void VKAPI_PTR w_CopyImageToBuffer(VkCommandBuffer c, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n,
                                   const VkBufferImageCopy* r) {
    DEFER(c, R.CopyImageToBuffer(c, s, l, d, n, r), {
        const VkBufferImageCopy* rr = copy(r, n);
        push([=] { R.CopyImageToBuffer(c, s, l, d, n, rr); });
    });
}
void VKAPI_PTR w_Dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    DEFER(c, R.Dispatch(c, x, y, z), push([=] { R.Dispatch(c, x, y, z); }););
}
void VKAPI_PTR w_DispatchIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o) {
    DEFER(c, R.DispatchIndirect(c, b, o), push([=] { R.DispatchIndirect(c, b, o); }););
}
void VKAPI_PTR w_Draw(VkCommandBuffer c, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    DEFER(c, R.Draw(c, vc, ic, fv, fi), push([=] { R.Draw(c, vc, ic, fv, fi); }););
}
void VKAPI_PTR w_DrawIndexed(VkCommandBuffer c, uint32_t n, uint32_t ic, uint32_t fi, int32_t vo, uint32_t finst) {
    DEFER(c, R.DrawIndexed(c, n, ic, fi, vo, finst), push([=] { R.DrawIndexed(c, n, ic, fi, vo, finst); }););
}
void VKAPI_PTR w_DrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    DEFER(c, R.DrawIndexedIndirect(c, b, o, n, s), push([=] { R.DrawIndexedIndirect(c, b, o, n, s); }););
}
void VKAPI_PTR w_DrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    DEFER(c, R.DrawIndirect(c, b, o, n, s), push([=] { R.DrawIndirect(c, b, o, n, s); }););
}
void VKAPI_PTR w_DrawIndexedIndirectCount(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co,
                                          uint32_t m, uint32_t s) {
    DEFER(c, R.DrawIndexedIndirectCount(c, b, o, cb, co, m, s), push([=] { R.DrawIndexedIndirectCount(c, b, o, cb, co, m, s); }););
}
void VKAPI_PTR w_DrawIndirectCount(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t m,
                                   uint32_t s) {
    DEFER(c, R.DrawIndirectCount(c, b, o, cb, co, m, s), push([=] { R.DrawIndirectCount(c, b, o, cb, co, m, s); }););
}
void VKAPI_PTR w_FillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkDeviceSize s, uint32_t d) {
    DEFER(c, R.FillBuffer(c, b, o, s, d), push([=] { R.FillBuffer(c, b, o, s, d); }););
}
void VKAPI_PTR w_PipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f,
                                 uint32_t mn, const VkMemoryBarrier* mb, uint32_t bn, const VkBufferMemoryBarrier* bb,
                                 uint32_t in, const VkImageMemoryBarrier* ib) {
    DEFER(c, R.PipelineBarrier(c, ss, ds, f, mn, mb, bn, bb, in, ib), {
        const VkMemoryBarrier* m2 = copy(mb, mn);
        const VkBufferMemoryBarrier* b2 = copy(bb, bn);
        const VkImageMemoryBarrier* i2 = copy(ib, in);
        push([=] { R.PipelineBarrier(c, ss, ds, f, mn, m2, bn, b2, in, i2); });
    });
}
void VKAPI_PTR w_PushConstants(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t s, const void* v) {
    DEFER(c, R.PushConstants(c, l, st, o, s, v), {
        const uint8_t* vv = copy(static_cast<const uint8_t*>(v), s);
        push([=] { R.PushConstants(c, l, st, o, s, vv); });
    });
}
void VKAPI_PTR w_ResetQueryPool(VkCommandBuffer c, VkQueryPool p, uint32_t f, uint32_t n) {
    DEFER(c, R.ResetQueryPool(c, p, f, n), push([=] { R.ResetQueryPool(c, p, f, n); }););
}
void VKAPI_PTR w_SetBlendConstants(VkCommandBuffer c, const float v[4]) {
    DEFER(c, R.SetBlendConstants(c, v), {
        const float a = v[0], b = v[1], d = v[2], e = v[3];
        push([=] {
            const float k[4] = {a, b, d, e};
            R.SetBlendConstants(c, k);
        });
    });
}
void VKAPI_PTR w_SetCullMode(VkCommandBuffer c, VkCullModeFlags m) { DEFER(c, R.SetCullMode(c, m), push([=] { R.SetCullMode(c, m); });); }
void VKAPI_PTR w_SetDepthBias(VkCommandBuffer c, float a, float b, float d) {
    DEFER(c, R.SetDepthBias(c, a, b, d), push([=] { R.SetDepthBias(c, a, b, d); }););
}
void VKAPI_PTR w_SetDepthCompareOp(VkCommandBuffer c, VkCompareOp o) {
    DEFER(c, R.SetDepthCompareOp(c, o), push([=] { R.SetDepthCompareOp(c, o); }););
}
void VKAPI_PTR w_SetDepthTestEnable(VkCommandBuffer c, VkBool32 e) {
    DEFER(c, R.SetDepthTestEnable(c, e), push([=] { R.SetDepthTestEnable(c, e); }););
}
void VKAPI_PTR w_SetDepthWriteEnable(VkCommandBuffer c, VkBool32 e) {
    DEFER(c, R.SetDepthWriteEnable(c, e), push([=] { R.SetDepthWriteEnable(c, e); }););
}
void VKAPI_PTR w_SetFrontFace(VkCommandBuffer c, VkFrontFace f) { DEFER(c, R.SetFrontFace(c, f), push([=] { R.SetFrontFace(c, f); });); }
void VKAPI_PTR w_SetScissor(VkCommandBuffer c, uint32_t first, uint32_t n, const VkRect2D* r) {
    DEFER(c, R.SetScissor(c, first, n, r), {
        const VkRect2D* rr = copy(r, n);
        push([=] { R.SetScissor(c, first, n, rr); });
    });
}
void VKAPI_PTR w_SetStencilCompareMask(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    DEFER(c, R.SetStencilCompareMask(c, f, m), push([=] { R.SetStencilCompareMask(c, f, m); }););
}
void VKAPI_PTR w_SetStencilOp(VkCommandBuffer c, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b, VkStencilOp d, VkCompareOp o) {
    DEFER(c, R.SetStencilOp(c, f, a, b, d, o), push([=] { R.SetStencilOp(c, f, a, b, d, o); }););
}
void VKAPI_PTR w_SetStencilReference(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r) {
    DEFER(c, R.SetStencilReference(c, f, r), push([=] { R.SetStencilReference(c, f, r); }););
}
void VKAPI_PTR w_SetStencilTestEnable(VkCommandBuffer c, VkBool32 e) {
    DEFER(c, R.SetStencilTestEnable(c, e), push([=] { R.SetStencilTestEnable(c, e); }););
}
void VKAPI_PTR w_SetStencilWriteMask(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    DEFER(c, R.SetStencilWriteMask(c, f, m), push([=] { R.SetStencilWriteMask(c, f, m); }););
}
void VKAPI_PTR w_SetVertexInput(VkCommandBuffer c, uint32_t bn, const VkVertexInputBindingDescription2EXT* b, uint32_t an,
                                const VkVertexInputAttributeDescription2EXT* a) {
    DEFER(c, R.SetVertexInput(c, bn, b, an, a), {
        const auto* bb = copy(b, bn);
        const auto* aa = copy(a, an);
        push([=] { R.SetVertexInput(c, bn, bb, an, aa); });
    });
}
void VKAPI_PTR w_SetViewport(VkCommandBuffer c, uint32_t first, uint32_t n, const VkViewport* v) {
    DEFER(c, R.SetViewport(c, first, n, v), {
        const VkViewport* vv = copy(v, n);
        push([=] { R.SetViewport(c, first, n, vv); });
    });
}
void VKAPI_PTR w_WriteTimestamp(VkCommandBuffer c, VkPipelineStageFlagBits s, VkQueryPool p, uint32_t q) {
    DEFER(c, R.WriteTimestamp(c, s, p, q), push([=] { R.WriteTimestamp(c, s, p, q); }););
}

}  // namespace

void install(VkContext& c) {
    if (g_installed.exchange(true)) return;
    if (NVN_FLAG("no_threaded_record_install")) {  // (the wrappers never put in: a test of the wrappers themselves)
        NVN_LOG("grabación en otro hilo: sin instalar\n");
        return;
    }
#define SWAP(global, field, wrapper)                                     \
    R.field = global;                                                    \
    if (global) global = wrapper;
    SWAP(vkCmdBeginRenderPass, BeginRenderPass, w_BeginRenderPass)
    SWAP(vkCmdEndRenderPass, EndRenderPass, w_EndRenderPass)
    SWAP(vkCmdBindDescriptorSets, BindDescriptorSets, w_BindDescriptorSets)
    SWAP(vkCmdBindIndexBuffer, BindIndexBuffer, w_BindIndexBuffer)
    SWAP(vkCmdBindPipeline, BindPipeline, w_BindPipeline)
    SWAP(vkCmdBindVertexBuffers, BindVertexBuffers, w_BindVertexBuffers)
    SWAP(vkCmdBlitImage, BlitImage, w_BlitImage)
    SWAP(vkCmdClearAttachments, ClearAttachments, w_ClearAttachments)
    SWAP(vkCmdClearColorImage, ClearColorImage, w_ClearColorImage)
    SWAP(vkCmdClearDepthStencilImage, ClearDepthStencilImage, w_ClearDepthStencilImage)
    SWAP(vkCmdCopyBuffer, CopyBuffer, w_CopyBuffer)
    SWAP(vkCmdCopyBufferToImage, CopyBufferToImage, w_CopyBufferToImage)
    SWAP(vkCmdCopyImage, CopyImage, w_CopyImage)
    SWAP(vkCmdCopyImageToBuffer, CopyImageToBuffer, w_CopyImageToBuffer)
    SWAP(vkCmdDispatch, Dispatch, w_Dispatch)
    SWAP(vkCmdDispatchIndirect, DispatchIndirect, w_DispatchIndirect)
    SWAP(vkCmdDraw, Draw, w_Draw)
    SWAP(vkCmdDrawIndexed, DrawIndexed, w_DrawIndexed)
    SWAP(vkCmdDrawIndexedIndirect, DrawIndexedIndirect, w_DrawIndexedIndirect)
    SWAP(vkCmdDrawIndirect, DrawIndirect, w_DrawIndirect)
    SWAP(c.draw_indexed_indirect_count, DrawIndexedIndirectCount, w_DrawIndexedIndirectCount)
    SWAP(c.draw_indirect_count, DrawIndirectCount, w_DrawIndirectCount)
    SWAP(vkCmdFillBuffer, FillBuffer, w_FillBuffer)
    SWAP(vkCmdPipelineBarrier, PipelineBarrier, w_PipelineBarrier)
    SWAP(vkCmdPushConstants, PushConstants, w_PushConstants)
    SWAP(vkCmdResetQueryPool, ResetQueryPool, w_ResetQueryPool)
    SWAP(vkCmdSetBlendConstants, SetBlendConstants, w_SetBlendConstants)
    SWAP(vkCmdSetCullModeEXT, SetCullMode, w_SetCullMode)
    SWAP(vkCmdSetDepthBias, SetDepthBias, w_SetDepthBias)
    SWAP(vkCmdSetDepthCompareOpEXT, SetDepthCompareOp, w_SetDepthCompareOp)
    SWAP(vkCmdSetDepthTestEnableEXT, SetDepthTestEnable, w_SetDepthTestEnable)
    SWAP(vkCmdSetDepthWriteEnableEXT, SetDepthWriteEnable, w_SetDepthWriteEnable)
    SWAP(vkCmdSetFrontFaceEXT, SetFrontFace, w_SetFrontFace)
    SWAP(vkCmdSetScissor, SetScissor, w_SetScissor)
    SWAP(vkCmdSetStencilCompareMask, SetStencilCompareMask, w_SetStencilCompareMask)
    SWAP(vkCmdSetStencilOpEXT, SetStencilOp, w_SetStencilOp)
    SWAP(vkCmdSetStencilReference, SetStencilReference, w_SetStencilReference)
    SWAP(vkCmdSetStencilTestEnableEXT, SetStencilTestEnable, w_SetStencilTestEnable)
    SWAP(vkCmdSetStencilWriteMask, SetStencilWriteMask, w_SetStencilWriteMask)
    SWAP(vkCmdSetVertexInputEXT, SetVertexInput, w_SetVertexInput)
    SWAP(vkCmdSetViewport, SetViewport, w_SetViewport)
    SWAP(vkCmdWriteTimestamp, WriteTimestamp, w_WriteTimestamp)
#undef SWAP
    std::thread(replay_loop).detach();
    NVN_LOG("grabación en otro hilo: instalada (no_threaded_record la apaga)\n");
}

void start(VkCommandBuffer cmd) {
    if (!g_installed.load() || !R.Draw || NVN_FLAG("no_threaded_record")) return;
    while (Q.reading.test_and_set(std::memory_order_acquire)) relax();  // (nothing is queued: finish made sure)
    spin_lock();
    Q.w_chunk = Q.w_offset = 0;
    Q.r_chunk = Q.r_offset = 0;
    Q.d_block = Q.d_offset = 0;
    Q.spin.store(NVN_FLAG("record_spin"), std::memory_order_release);
    Q.cmd.store(cmd, std::memory_order_release);
    spin_unlock();
    Q.reading.clear(std::memory_order_release);
    wake_reader();  // (asleep since the last finish)
}

void finish() {
    if (!Q.cmd.load(std::memory_order_relaxed)) return;
    spin_lock();
    Q.cmd.store(VK_NULL_HANDLE, std::memory_order_release);  // (anything after this goes straight to the driver)
    const uint64_t target = Q.written.load(std::memory_order_relaxed);
    spin_unlock();
    if (!Q.spin.load(std::memory_order_relaxed)) {
        // The last calls here: the replay thread is at most a nap behind, and waking it would take longer than making
        // them. If it is in the middle of a batch, that first (it stops at what was written when it began).
        for (int tries = 0; Q.reading.test_and_set(std::memory_order_acquire); tries++) {
            if (tries < 4000) relax();
            else sched_yield();
        }
        drain();
        Q.reading.clear(std::memory_order_release);
        Q.notified = target;
        return;
    }
    wake_reader();
    // Wait for the replay to make every queued call (spin briefly, then sleep on the condition variable)
    for (int spin = 0; spin < 300 && Q.done.load(std::memory_order_acquire) != target; spin++) sched_yield();
    if (Q.done.load(std::memory_order_acquire) != target) {
        std::unique_lock g(Q.m);
        Q.waiting.store(true, std::memory_order_release);
        Q.idle.wait(g, [&] { return Q.done.load(std::memory_order_acquire) == target; });
        Q.waiting.store(false, std::memory_order_relaxed);
    }
    Q.notified = target;
}

}  // namespace nvn::vk_defer
