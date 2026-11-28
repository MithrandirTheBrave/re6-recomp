#pragma once
#include "nnsdk/nvn/vk.h"
#include "nnsdk/re6_sight.h"

namespace nvn {
struct Texture;

// The compute pipeline that reads the depths (shaders/sight_depth.comp): made the first time it is asked for; null if
// it can't be made. Its set: 0 the depth texture (a combined image sampler), 1 the probe's buffer (a storage buffer).
struct SightReader {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    uint32_t groups = 0;  // of the dispatch (x)
};
const SightReader* sight_reader();

// One reading of the scene's depth at the pixels of the points re6_sight.h's asker watches. The executor has a few:
// fill() when it is about to record the dispatch (the pixels go into the buffer), collect() once the GPU has run it.
struct SightProbe {
    VkBuffer buffer = VK_NULL_HANDLE;  // the pixels asked for and, after them, their depths
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    float a = 0, b = 0;  // the projection's depth: z/w = a + b/w
    int count = 0;
    int width = 0, height = 0;  // the depth texture's (DEBUG: sight_log)
    const void* texture = nullptr;
    struct Sample {
        uint64_t id;
        float distance;  // the point's w
        bool on_screen;
    } samples[nnsdk::kSightPoints];

    // false: nothing to read (nobody asks, or no buffer)
    bool fill(const Texture& depth, const float matrix[16]);
    void collect();
};
}  // namespace nvn
