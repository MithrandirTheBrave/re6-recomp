// Resident Evil 6: can the camera see a point? For the aim assist (re6_aim.cpp), which must not lock onto an enemy
// behind a wall. The renderer answers from the picture itself: the points asked for are projected with the scene's own
// view-projection matrix and the depth buffer is read at those pixels (nvn/sight_probe.cpp, once a frame); a
// point is hidden when what was drawn there is well in front of it. So what counts is what is on screen: walls, doors,
// pillars, another enemy in front. The answers are a frame or two old.
#pragma once

#include <cstdint>

namespace nnsdk {

constexpr int kSightPoints = 48;

struct SightPoint {
    uint64_t id;  // the asker's (comes back with the answer)
    float x, y, z;  // the world's
};
enum class Sight : uint8_t {
    Unknown,  // off the screen, behind the player's own character on it, or the renderer can't say
    Seen,
    Hidden,
};
struct SightAnswer {
    uint64_t id;
    Sight sight;
    float distance, drawn;  // along the view: the point's, and what was drawn at its pixel (centimetres; 0 if unknown)
};

// The asker (any thread): the points to watch from now on (they replace the last ones; none: stop asking)...
void re6_sight_ask(const SightPoint* points, int count);
// ...and the last answers (at most `max`; `serial` goes up with each new set): how many
int re6_sight_answers(SightAnswer* out, int max, uint64_t* serial);

// The renderer: is anyone asking (an atomic: fine per frame), the points, and its answers
bool re6_sight_wanted();
int re6_sight_take(SightPoint* out, int max);
void re6_sight_give(const SightAnswer* answers, int count);

}  // namespace nnsdk
