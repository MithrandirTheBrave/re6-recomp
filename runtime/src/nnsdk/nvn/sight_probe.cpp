// See sight_probe.h and re6_sight.h.
//
// The depths are read by a compute shader (shaders/sight_depth.comp) that samples the scene's depth texture at the
// pixels asked for and leaves them in a buffer the CPU has mapped. The executor records it in the frame's own commands,
// when the game is about to clear that depth buffer (RE6 clears it once the scene is drawn, before the frame is
// presented: read at present, by copy or by shader, it was 1.0 at every pixel).
//
// How the depth is read was settled from what came back (RE6, 2026-11-29: 512 readings of enemies' heads and chests, each
// tried four ways): the scene's row 0 is the top of the picture while the game's clip space has y up (so the row is
// flipped), and the depth kept is the projection's z/w as it is (0 at the near plane; not NVN's other depth mode, half
// of it plus a half). That way 280 of the 512 put what was drawn at the point itself, the rest in front of it (someone
// or something in the way) or behind it (the point missed the body); the unflipped row matched in 147 (heads near the
// middle of the picture are on both rows), the halved depth in 8.

#include "nnsdk/nvn/sight_probe.h"

#include <chrono>
#include <cmath>
#include <cstring>

#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/objects.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/resource_access.h"
#include "nnsdk/nvn/shaders/spirv.h"

namespace nvn {
namespace {

constexpr int kSlots = 128;  // the shader's (sight_depth.comp): the points, then the grid
constexpr int kGrid = 3;     // DEBUG (sight_log): a grid over the whole picture
constexpr float kOwnBody = 200.0f;  // what is drawn nearer the camera than this (cm) is the player's own body
constexpr int kGridAt = nnsdk::kSightPoints;
static_assert(kGridAt + kGrid * kGrid <= kSlots);
constexpr size_t kValues = kSlots * 16;  // where the depths start in the buffer (after ivec4 at[kSlots])

// The pipeline, made once
struct Reader : SightReader {
    bool failed = false;

    bool fail(const char* why) {
        NVN_LOG("sight: %s; the aim assist won't know what is behind a wall\n", why);
        failed = true;
        return false;
    }
    bool setup() {
        if (pipeline) return true;
        if (failed) return false;
        VkContext* c = vk();
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(c->device, &si, nullptr, &sampler) != VK_SUCCESS) return fail("vkCreateSampler");
        const VkDescriptorSetLayoutBinding bindings[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.bindingCount = 2;
        dl.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(c->device, &dl, nullptr, &set_layout) != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout");
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout;
        if (vkCreatePipelineLayout(c->device, &pl, nullptr, &layout) != VK_SUCCESS) return fail("vkCreatePipelineLayout");
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof k_sight_depth_spv;
        mi.pCode = k_sight_depth_spv;
        VkShaderModule module;
        if (vkCreateShaderModule(c->device, &mi, nullptr, &module) != VK_SUCCESS) return fail("vkCreateShaderModule");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = layout;
        const VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        vkDestroyShaderModule(c->device, module, nullptr);
        if (r != VK_SUCCESS) {
            pipeline = VK_NULL_HANDLE;
            return fail("vkCreateComputePipelines");
        }
        groups = kSlots / 64;
        return true;
    }
};
Reader g_reader;

bool make_buffer(SightProbe& p) {
    VkContext* c = vk();
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = kValues + kSlots * 4;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (vkCreateBuffer(c->device, &bi, nullptr, &p.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c->device, p.buffer, &req);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t k = 0; k < c->memory.memoryTypeCount && type == UINT32_MAX; k++)
        if ((req.memoryTypeBits >> k & 1) && (c->memory.memoryTypes[k].propertyFlags & want) == want) type = k;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* mapped = nullptr;
    if (type == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &p.memory) != VK_SUCCESS ||
        vkBindBufferMemory(c->device, p.buffer, p.memory, 0) != VK_SUCCESS ||
        vkMapMemory(c->device, p.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        if (p.memory) vkFreeMemory(c->device, p.memory, nullptr);
        vkDestroyBuffer(c->device, p.buffer, nullptr);
        p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE;
        return false;
    }
    p.mapped = static_cast<uint8_t*>(mapped);
    return true;
}

// What was drawn `d` deep is this far along the view (0: nothing drawn there, or behind the camera)
float distance_of(float d, float a, float b) {
    const float den = d - a;
    if (std::fabs(den) < 1e-9f) return 0.0f;
    const float w = b / den;
    return w > 0.0f && std::isfinite(w) ? w : 0.0f;
}

float value_at(const SightProbe& p, int slot) {
    float v;
    memcpy(&v, p.mapped + kValues + static_cast<size_t>(slot) * 4, sizeof v);
    return v;
}

}  // namespace

const SightReader* sight_reader() { return g_reader.setup() ? &g_reader : nullptr; }

bool SightProbe::fill(const Texture& depth, const float m[16]) {
    if (!nnsdk::re6_sight_wanted()) return false;
    nnsdk::SightPoint points[nnsdk::kSightPoints];
    const int n = nnsdk::re6_sight_take(points, nnsdk::kSightPoints);
    width = depth.desc.width, height = depth.desc.height, texture = &depth;
    if (!n || width < 2 || height < 2 || (!buffer && !make_buffer(*this))) return false;
    // clip = x * m[0..3] + y * m[4..7] + z * m[8..11] + m[12..15]; its z is a * w + b (the columns 2 and 3 are along the
    // same direction: the view's)
    const float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
    if (ww < 1e-6f) return false;
    a = (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww;
    b = m[14] - a * m[15];
    count = n;
    int32_t at[kSlots][4] = {};
    for (int k = 0; k < n; k++) {
        const nnsdk::SightPoint& p = points[k];
        const float cx = p.x * m[0] + p.y * m[4] + p.z * m[8] + m[12], cy = p.x * m[1] + p.y * m[5] + p.z * m[9] + m[13];
        const float cw = p.x * m[3] + p.y * m[7] + p.z * m[11] + m[15];
        Sample& s = samples[k];
        s = {p.id, cw, false};
        if (cw <= 1.0f || std::fabs(cx) >= cw || std::fabs(cy) >= cw) continue;  // behind the camera or off the screen
        s.on_screen = true;
        const int px = std::min(width - 1, static_cast<int>((cx / cw * 0.5f + 0.5f) * width));
        const int py = std::min(height - 1, static_cast<int>((cy / cw * 0.5f + 0.5f) * height));
        at[k][0] = px;
        at[k][1] = height - 1 - py;  // (clip y is up, row 0 is the top)
    }
    for (int g = 0; g < kGrid * kGrid; g++) {
        at[kGridAt + g][0] = (2 * (g % kGrid) + 1) * width / (2 * kGrid);
        at[kGridAt + g][1] = (2 * (g / kGrid) + 1) * height / (2 * kGrid);
    }
    memcpy(mapped, at, sizeof at);
    return true;
}

void SightProbe::collect() {
    nnsdk::SightAnswer answers[nnsdk::kSightPoints];
    // DEBUG (<data>/sight_log, live): once a second, what was read for the first points on the screen
    static auto logged = std::chrono::steady_clock::now();
    const bool log = NVN_FLAG("sight_log") && std::chrono::steady_clock::now() - logged > std::chrono::seconds(1);
    if (log) {
        logged = std::chrono::steady_clock::now();
        int shown = 0;
        for (int k = 0; k < count && shown < 6; k++) {
            if (!samples[k].on_screen) continue;
            shown++;
            NVN_LOG("sight: point %d (%#llx) %.0f cm along the view; read %.7f, %.0f cm; z/w = %.5f + %.3f/w\n", k,
                    static_cast<unsigned long long>(samples[k].id), samples[k].distance, value_at(*this, k),
                    distance_of(value_at(*this, k), a, b), a, b);
        }
        if (!shown) NVN_LOG("sight: %d points, none on the screen\n", count);
        char grid[200] = "";
        for (int g = 0; g < kGrid * kGrid; g++)
            snprintf(grid + strlen(grid), sizeof grid - strlen(grid), " %.6f", value_at(*this, kGridAt + g));
        NVN_LOG("sight: depth texture %p %dx%d, a 3x3 grid of it:%s\n", texture, width, height, grid);
    }
    for (int k = 0; k < count; k++) {
        const Sample& s = samples[k];
        answers[k] = {s.id, nnsdk::Sight::Unknown, s.distance, 0.0f};
        if (!s.on_screen) continue;
        const float seen = distance_of(value_at(*this, k), a, b);
        answers[k].drawn = seen;
        // Hidden: something drawn well in front of it (a wall, a door, someone else). A head's own surface is some
        // 10 cm in front of its joint; an arm raised in front of the face, 30.
        // What is within 2 m of the camera is the player's own character and gun, between the camera and half the
        // picture (enemies 3 to 10 m off were read at 93 to 149 cm: the player's back). What is behind them can't be
        // told from the picture: Unknown, and the asker keeps what it knew. (Taken as seen, an enemy behind a wall was
        // locked onto whenever the player's own back covered it: read at 130 to 149 cm, the wall being at 3 to 4 m.)
        const float margin = std::fmax(45.0f, 0.06f * s.distance);
        if (seen > 0.0f && seen < kOwnBody && s.distance > kOwnBody + margin) continue;
        answers[k].sight = seen > 0.0f && seen < s.distance - margin ? nnsdk::Sight::Hidden : nnsdk::Sight::Seen;
    }
    nnsdk::re6_sight_give(answers, count);
}

}  // namespace nvn
