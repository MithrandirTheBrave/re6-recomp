// The picture filters at present (see picture_filter.h). On the presenting thread, with executor_mutex() held by the
// caller, as fsr.cpp.

#include "nnsdk/nvn/picture_filter.h"

#include <chrono>
#include <cmath>
#include <cstring>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/present_image.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/shaders/spirv.h"

namespace nvn::picture_filter {
namespace {

struct Settings {
    bool ps1 = false, scanlines = false, vhs = false;
    float hue = 0, saturation = 0, temperature = 0, tint = 0, contrast = 0, brightness = 0;
    bool colour() const { return hue || saturation || temperature || tint || contrast || brightness; }
    bool any() const { return ps1 || scanlines || vhs || colour(); }
};

// The settings, read from mhr.ini at most once a second (it's the presenting thread: no file per frame)
const Settings& settings() {
    static Settings s;
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return s;
    last = now;
    const auto values = nnsdk::ini::read();
    auto number = [&](const char* name, float lo, float hi) {
        const auto it = values.find(name);
        return it == values.end() ? 0.0f : std::fmin(hi, std::fmax(lo, strtof(it->second.c_str(), nullptr)));
    };
    Settings n;
    n.ps1 = nnsdk::ini::on(values, "ps1_filter", false);
    n.scanlines = nnsdk::ini::on(values, "ps1_scanlines", false);
    n.vhs = nnsdk::ini::on(values, "vhs_filter", false);
    n.hue = number("color_hue", -180, 180);
    n.saturation = number("color_saturation", -100, 100);
    n.temperature = number("color_temperature", -100, 100);
    n.tint = number("color_tint", -100, 100);
    n.contrast = number("color_contrast", -100, 100);
    n.brightness = number("color_brightness", -100, 100);
    if (n.any() != s.any()) NVN_LOG("filtros de imagen: %s\n", n.any() ? "encendidos" : "apagados");
    s = n;
    return s;
}

// 3x4 affine colour matrices (rows: r, g, b; columns: r, g, b, offset)
struct M {
    float m[3][4];
};
M identity() { return {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}; }
M mul(const M& a, const M& b) {  // a after b
    M r{};
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        r.m[i][3] = a.m[i][0] * b.m[0][3] + a.m[i][1] * b.m[1][3] + a.m[i][2] * b.m[2][3] + a.m[i][3];
    }
    return r;
}

M colour_matrix(const Settings& s) {
    constexpr float lr = 0.299f, lg = 0.587f, lb = 0.114f;
    M out = identity();
    // saturation: around the luma
    const float sat = 1.0f + s.saturation / 100.0f;
    M sm{{{lr + (1 - lr) * sat, lg - lg * sat, lb - lb * sat, 0},
          {lr - lr * sat, lg + (1 - lg) * sat, lb - lb * sat, 0},
          {lr - lr * sat, lg - lg * sat, lb + (1 - lb) * sat, 0}}};
    out = mul(sm, out);
    // hue: a turn around the grey axis (the usual YIQ-style rotation)
    if (s.hue) {
        const float a = s.hue * 3.14159265f / 180.0f, c = std::cos(a), n = std::sin(a);
        M hm{{{lr + c * (1 - lr) + n * -lr, lg + c * -lg + n * -lg, lb + c * -lb + n * (1 - lb), 0},
              {lr + c * -lr + n * 0.143f, lg + c * (1 - lg) + n * 0.140f, lb + c * -lb + n * -0.283f, 0},
              {lr + c * -lr + n * -(1 - lr), lg + c * -lg + n * lg, lb + c * (1 - lb) + n * lb, 0}}};
        out = mul(hm, out);
    }
    // temperature (warm: more red, less blue) and tint (magenta: less green)
    const float t = s.temperature / 100.0f * 0.2f, g = s.tint / 100.0f * 0.2f;
    M tm{{{1 + t, 0, 0, 0}, {0, 1 - g, 0, 0}, {0, 0, 1 - t, 0}}};
    out = mul(tm, out);
    // contrast around the middle grey, then brightness
    const float k = 1.0f + s.contrast / 100.0f, b = s.brightness / 100.0f * 0.5f;
    M cm{{{k, 0, 0, 0.5f * (1 - k) + b}, {0, k, 0, 0.5f * (1 - k) + b}, {0, 0, k, 0.5f * (1 - k) + b}}};
    return mul(cm, out);
}

uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags props) {
    const VkPhysicalDeviceMemoryProperties& m = vk()->memory;
    for (uint32_t k = 0; k < m.memoryTypeCount; k++)
        if ((bits & (1u << k)) && (m.memoryTypes[k].propertyFlags & props) == props) return k;
    return UINT32_MAX;
}

// The size the filters work at for a picture `out` big on the window: its own, or with the VHS filter about 480 lines
// in the same shape (a tape has no more, and the scaling up afterwards is part of the look)
VkExtent2D work_extent(const Settings& s, VkExtent2D out) {
    if (!s.vhs || out.height <= 480 || !out.width) return out;
    return {std::max(1u, static_cast<uint32_t>(std::lround(480.0 * out.width / out.height))), 480};
}

class Filter {
public:
    void release_if_resized(VkExtent2D window) {
        const VkExtent2D out = work_extent(settings(), window);
        if (!out_.image || (extent_.width == out.width && extent_.height == out.height)) return;
        std::lock_guard lock(vk_queue_mutex());
        if (vkQueueWaitIdle(vk()->queue) != VK_SUCCESS) return;
        release(out_);
        extent_ = {};
    }

    bool record(VkCommandBuffer cmd, VkImageView src, VkExtent2D in, VkExtent2D viewport, VkImage dst, VkFormat format,
                VkExtent2D window, VkOffset2D at) {
        const Settings& s = settings();
        if (failed_ || !src || !s.any() || format != VK_FORMAT_R8G8B8A8_UNORM) return false;
        const VkExtent2D out = work_extent(s, window);
        if (!setup() || !image(out)) return false;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        if (pending_layout_) {
            pending_layout_ = false;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = out_.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
        }
        const M cm = colour_matrix(s);
        float pc[20] = {float(viewport.width) / float(in.width), float(viewport.height) / float(in.height), 0, 0,
                        float(out.width), float(out.height), s.ps1 ? 1.0f : 0.0f, s.scanlines ? 1.0f : 0.0f};
        // The VHS filter (it takes the PS1 look's place while both are on): its own shader, with a number that changes
        // every frame where the PS1 switch goes (the noise and the lines' wobble)
        const bool vhs = s.vhs && vhs_pipeline_;
        if (vhs) pc[6] = static_cast<float>(++vhs_frame_ % 4096), pc[7] = 0.0f;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) pc[8 + r * 4 + c] = cm.m[r][c];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vhs ? vhs_pipeline_ : pipeline_);
        VkDescriptorImageInfo source{sampler_, src, VK_IMAGE_LAYOUT_GENERAL}, store{VK_NULL_HANDLE, out_.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[0].pImageInfo = &source;
        w[1].dstBinding = 1;
        w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[1].pImageInfo = &store;
        push_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 2, w);
        vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cmd, (out.width + 7) / 8, (out.height + 7) / 8, 1);
        if (out.width == window.width && out.height == window.height) put_picture(cmd, out_.image, out_.view, dst, format, {at, out});
        else put_picture_scaled(cmd, out_.image, out_.view, out, dst, format, {at, window});
        return true;
    }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    static void release(Image& img) {
        const auto device = vk()->device;
        vkDestroyImageView(device, img.view, nullptr);
        vkDestroyImage(device, img.image, nullptr);
        vkFreeMemory(device, img.memory, nullptr);
        img = {};
    }
    bool fail(const char* why) {
        NVN_LOG("filtros de imagen: %s; sin filtros\n", why);
        failed_ = true;
        return false;
    }
    bool setup() {
        if (pipeline_) return true;
        VkContext* c = vk();
        if (!c->push_descriptor) return fail("sin VK_KHR_push_descriptor");
        push_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR"));
        if (!push_) return fail("sin vkCmdPushDescriptorSetKHR");
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(c->device, &si, nullptr, &sampler_) != VK_SUCCESS) return fail("vkCreateSampler");
        const VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dl.bindingCount = 2;
        dl.pBindings = b;
        if (vkCreateDescriptorSetLayout(c->device, &dl, nullptr, &set_layout_) != VK_SUCCESS)
            return fail("vkCreateDescriptorSetLayout");
        const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(c->device, &pl, nullptr, &layout_) != VK_SUCCESS) return fail("vkCreatePipelineLayout");
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof k_picture_filter_spv;
        mi.pCode = k_picture_filter_spv;
        VkShaderModule module;
        if (vkCreateShaderModule(c->device, &mi, nullptr, &module) != VK_SUCCESS) return fail("vkCreateShaderModule");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = layout_;
        const VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline_);
        vkDestroyShaderModule(c->device, module, nullptr);
        if (r != VK_SUCCESS) return fail("vkCreateComputePipelines");
        // The VHS filter's shader, with the same layout (without it, the other filters still work)
        mi.codeSize = sizeof k_picture_vhs_spv;
        mi.pCode = k_picture_vhs_spv;
        if (vkCreateShaderModule(c->device, &mi, nullptr, &module) == VK_SUCCESS) {
            ci.stage.module = module;
            if (vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, nullptr, &vhs_pipeline_) != VK_SUCCESS)
                vhs_pipeline_ = VK_NULL_HANDLE;
            vkDestroyShaderModule(c->device, module, nullptr);
        }
        if (!vhs_pipeline_) NVN_LOG("filtros de imagen: the VHS filter's pipeline was not made\n");
        NVN_LOG("filtros de imagen: listos\n");
        return true;
    }
    bool image(VkExtent2D out) {
        if (out_.image && extent_.width == out.width && extent_.height == out.height) return true;
        if (out_.image) return false;  // (release_if_resized frees it between pictures)
        VkContext* c = vk();
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {out.width, out.height, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(c->device, &ii, nullptr, &out_.image) != VK_SUCCESS) return fail("vkCreateImage");
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(c->device, out_.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &out_.memory) != VK_SUCCESS ||
            vkBindImageMemory(c->device, out_.image, out_.memory, 0) != VK_SUCCESS) {
            release(out_);
            return fail("sin memoria para su imagen");
        }
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = out_.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(c->device, &vi, nullptr, &out_.view) != VK_SUCCESS) {
            release(out_);
            return fail("vkCreateImageView");
        }
        extent_ = out;
        pending_layout_ = true;
        return true;
    }

    bool failed_ = false, pending_layout_ = false;
    PFN_vkCmdPushDescriptorSetKHR push_ = nullptr;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkPipeline vhs_pipeline_ = VK_NULL_HANDLE;
    uint32_t vhs_frame_ = 0;
    Image out_;
    VkExtent2D extent_{};
};

Filter g_filter;

}  // namespace

bool active() { return settings().any(); }

bool record(VkCommandBuffer cmd, VkImageView src, VkExtent2D src_extent, VkExtent2D viewport, VkImage dst,
            VkFormat dst_format, VkExtent2D dst_extent, VkOffset2D dst_offset) {
    return g_filter.record(cmd, src, src_extent, viewport, dst, dst_format, dst_extent, dst_offset);
}

void release_if_resized(VkExtent2D output) { g_filter.release_if_resized(output); }

}  // namespace nvn::picture_filter
