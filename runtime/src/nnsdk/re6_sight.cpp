// See re6_sight.h: the points asked for and the last answers, between the aim's thread and the presenting one.
#include "nnsdk/re6_sight.h"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace nnsdk {
namespace {
std::mutex g_m;
SightPoint g_points[kSightPoints];
int g_point_count = 0;
SightAnswer g_answers[kSightPoints];
int g_answer_count = 0;
uint64_t g_serial = 0;
std::atomic<bool> g_wanted{false};
}  // namespace

void re6_sight_ask(const SightPoint* points, int count) {
    std::lock_guard lock(g_m);
    g_point_count = std::clamp(count, 0, kSightPoints);
    std::copy(points, points + g_point_count, g_points);
    g_wanted.store(g_point_count > 0, std::memory_order_relaxed);
}

int re6_sight_answers(SightAnswer* out, int max, uint64_t* serial) {
    std::lock_guard lock(g_m);
    const int n = std::min(g_answer_count, max);
    std::copy(g_answers, g_answers + n, out);
    if (serial) *serial = g_serial;
    return n;
}

bool re6_sight_wanted() { return g_wanted.load(std::memory_order_relaxed); }

int re6_sight_take(SightPoint* out, int max) {
    std::lock_guard lock(g_m);
    const int n = std::min(g_point_count, max);
    std::copy(g_points, g_points + n, out);
    return n;
}

void re6_sight_give(const SightAnswer* answers, int count) {
    std::lock_guard lock(g_m);
    g_answer_count = std::clamp(count, 0, kSightPoints);
    std::copy(answers, answers + g_answer_count, g_answers);
    ++g_serial;
}

}  // namespace nnsdk
