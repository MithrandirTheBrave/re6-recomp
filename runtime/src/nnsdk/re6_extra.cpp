// SDK functions Resident Evil 6 imports that MH Rise didn't (the RE6 port's additions). Game objects stay opaque: the
// state lives in tables looked up by the object's address, as in the rest of nnsdk.

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "nnsdk/os.h"
#include "nnsdk/types.h"

namespace nn::os {

struct BarrierType;

namespace {
struct HostBarrier {
    std::mutex m;
    std::condition_variable cv;
    int need = 0, arrived = 0;
    uint64_t generation = 0;
};
std::mutex g_barriers_m;
std::unordered_map<BarrierType*, HostBarrier*> g_barriers;

HostBarrier* barrier(BarrierType* b) {
    std::lock_guard<std::mutex> lock(g_barriers_m);
    auto& p = g_barriers[b];
    if (!p) p = new HostBarrier;
    return p;
}
}  // namespace

// A barrier for `count` threads: each AwaitBarrier waits until all of them have arrived, then the next round starts.
void InitializeBarrier(BarrierType* b, int count) {
    HostBarrier* h = barrier(b);
    std::lock_guard<std::mutex> lock(h->m);
    h->need = count;
    h->arrived = 0;
    h->generation = 0;
}

void AwaitBarrier(BarrierType* b) {
    HostBarrier* h = barrier(b);
    std::unique_lock<std::mutex> lock(h->m);
    const uint64_t gen = h->generation;
    if (++h->arrived >= h->need) {
        h->arrived = 0;
        h->generation++;
        h->cv.notify_all();
        return;
    }
    h->cv.wait(lock, [&] { return h->generation != gen; });
}

void FinalizeBarrier(BarrierType* b) {
    std::lock_guard<std::mutex> lock(g_barriers_m);
    auto it = g_barriers.find(b);
    if (it == g_barriers.end()) return;
    delete it->second;
    g_barriers.erase(it);
}

}  // namespace nn::os

namespace nn::settings {
struct LanguageCode {  // as in settings.cpp
    char string[8];
};
bool operator==(const LanguageCode& a, const LanguageCode& b) { return strncmp(a.string, b.string, 8) == 0; }
}  // namespace nn::settings

namespace nn::vi {
struct DisplayInfo {
    char name[0x40];
    bool has_layer_limit;
    int64_t layer_count_max, layer_width_max, layer_height_max;
};
static_assert(sizeof(DisplayInfo) == 0x60);
struct Layer;
enum ScalingMode : int {};

// One display, the console's built-in one, as the SDK names it.
int ListDisplays(DisplayInfo* out, int count) {
    if (count < 1) return 0;
    memset(out, 0, sizeof *out);
    strcpy(out->name, "Default");
    out->has_layer_limit = true;
    out->layer_count_max = 1;
    out->layer_width_max = 1920;
    out->layer_height_max = 1080;
    return 1;
}
Result SetLayerScalingMode(Layer*, ScalingMode) { return ResultSuccess; }
}  // namespace nn::vi

namespace nn::hid {
// The event the SDK signals when a controller's style changes (connects, disconnects). RE6 binds one per Npad id and
// only starts reading a controller after its event fired: the handheld is connected from the start, so it begins
// signaled (with the stub nothing ever came and "PRESS ANY BUTTON" never saw a press).
void BindNpadStyleSetUpdateEvent(const unsigned int& id, nn::os::SystemEventType* event, nn::os::EventClearMode mode) {
    nnsdk::create_system_event(event, mode == nn::os::EventClearMode_AutoClear, true);
    printf("[hid] BindNpadStyleSetUpdateEvent id %#x\n", id);
}
}  // namespace nn::hid
