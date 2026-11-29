#include "nnsdk/nvn/present_rotate.h"

#include <vector>

#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/shaders/spirv.h"

namespace nvn::present_rotate {
namespace {

struct Target {
    VkImage image;
    VkImageView view;
    VkFramebuffer framebuffer;
};

struct State {
    int degrees = 0;
    VkExtent2D window{};  // the picture's orientation
    VkExtent2D image{};   // the swapchain images'
    bool failed = false;
    PFN_vkCmdPushDescriptorSetKHR push = nullptr;
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;  // the render pass's and the pipeline's
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::vector<Target> targets;
};
State S;

bool fail(const char* why) {
    NVN_LOG("pre-rotation: %s; the picture is not drawn turned\n", why);
    S.failed = true;
    return false;
}

VkShaderModule module(const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = size;
    mi.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vk()->device, &mi, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

bool setup() {
    if (S.layout) return true;
    VkContext* c = vk();
    S.push = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR"));
    if (!c->push_descriptor || !S.push) return fail("no VK_KHR_push_descriptor");
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(c->device, &si, nullptr, &S.linear) != VK_SUCCESS) return fail("vkCreateSampler");
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(c->device, &si, nullptr, &S.nearest) != VK_SUCCESS) return fail("vkCreateSampler");
    const VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dl.bindingCount = 1;
    dl.pBindings = &b;
    if (vkCreateDescriptorSetLayout(c->device, &dl, nullptr, &S.set_layout) != VK_SUCCESS)
        return fail("vkCreateDescriptorSetLayout");
    const VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT, 0, 24};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &S.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pc;
    if (vkCreatePipelineLayout(c->device, &pl, nullptr, &S.layout) != VK_SUCCESS) return fail("vkCreatePipelineLayout");
    return true;
}

// The render pass and the pipeline, for the swapchain's format (one, in practice)
bool pipeline(VkFormat format) {
    if (S.pipeline && S.format == format) return true;
    VkContext* c = vk();
    forget_targets();
    if (S.pipeline) vkDestroyPipeline(c->device, S.pipeline, nullptr);
    if (S.pass) vkDestroyRenderPass(c->device, S.pass, nullptr);
    S.pipeline = VK_NULL_HANDLE, S.pass = VK_NULL_HANDLE;

    // The image comes and goes in TRANSFER_DST_OPTIMAL, as the paths that copy into it leave it. Cleared, never
    // loaded: the picture, and black around it when it isn't the screen's shape.
    VkAttachmentDescription at{};
    at.format = format;
    at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = at.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &at;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    if (vkCreateRenderPass(c->device, &rp, nullptr, &S.pass) != VK_SUCCESS) return fail("vkCreateRenderPass");

    const VkShaderModule vert = module(k_present_turn_vert_spv, sizeof k_present_turn_vert_spv);
    const VkShaderModule frag = module(k_present_turn_frag_spv, sizeof k_present_turn_frag_spv);
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    const VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = S.layout;
    gi.renderPass = S.pass;
    const VkResult r = vert && frag ? vkCreateGraphicsPipelines(c->device, VK_NULL_HANDLE, 1, &gi, nullptr, &S.pipeline)
                                    : VK_ERROR_INITIALIZATION_FAILED;
    if (vert) vkDestroyShaderModule(c->device, vert, nullptr);
    if (frag) vkDestroyShaderModule(c->device, frag, nullptr);
    if (r != VK_SUCCESS) return fail("its pipeline was not made");
    S.format = format;
    NVN_LOG("pre-rotation: ready (format %d)\n", format);
    return true;
}

const Target* target(VkImage image) {
    for (const Target& t : S.targets)
        if (t.image == image) return &t;
    VkContext* c = vk();
    Target t{image, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = S.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(c->device, &vi, nullptr, &t.view) != VK_SUCCESS) return nullptr;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = S.pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &t.view;
    fi.width = S.image.width;
    fi.height = S.image.height;
    fi.layers = 1;
    if (vkCreateFramebuffer(c->device, &fi, nullptr, &t.framebuffer) != VK_SUCCESS) {
        vkDestroyImageView(c->device, t.view, nullptr);
        return nullptr;
    }
    S.targets.push_back(t);
    return &S.targets.back();
}

}  // namespace

void set(int degrees, VkExtent2D window) {
    S.degrees = degrees == 90 || degrees == 270 ? degrees : 0;
    S.window = window;
    S.image = S.degrees ? VkExtent2D{window.height, window.width} : window;
}

int degrees() { return S.failed ? 0 : S.degrees; }

bool available() { return !S.failed && vk() && vk()->push_descriptor; }

// Turned a quarter clockwise (90), the window's top left corner is the image's top right one: the window's (x, y) is
// the image's (H - 1 - y, x). The other way (270): (y, W - 1 - x).
VkRect2D turned(VkRect2D r) {
    const int32_t w = static_cast<int32_t>(S.window.width), h = static_cast<int32_t>(S.window.height);
    const int32_t rw = static_cast<int32_t>(r.extent.width), rh = static_cast<int32_t>(r.extent.height);
    if (S.degrees == 90) return {{h - r.offset.y - rh, r.offset.x}, {r.extent.height, r.extent.width}};
    if (S.degrees == 270) return {{r.offset.y, w - r.offset.x - rw}, {r.extent.height, r.extent.width}};
    return r;
}

bool draw(VkCommandBuffer cmd, VkImageView source, VkExtent2D size, VkRect2D crop, bool linear, VkImage image,
          VkFormat format, VkRect2D at) {
    if (!S.degrees || S.failed || !source || !size.width || !size.height) return false;
    if (!setup() || !pipeline(format)) return false;
    const Target* t = target(image);
    if (!t) return fail("no framebuffer for a swapchain image");

    VkClearValue black{};
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = S.pass;
    bi.framebuffer = t->framebuffer;
    bi.renderArea = {{0, 0}, S.image};
    bi.clearValueCount = 1;
    bi.pClearValues = &black;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, S.pipeline);
    const VkRect2D to = turned(at);
    const VkViewport viewport{static_cast<float>(to.offset.x), static_cast<float>(to.offset.y),
                              static_cast<float>(to.extent.width), static_cast<float>(to.extent.height), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &to);
    const VkDescriptorImageInfo in{linear ? S.linear : S.nearest, source, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &in;
    S.push(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, S.layout, 0, 1, &w);
    // The source coordinates over the viewport (p from 0 to 1 each way). Turned 90, the image's x runs up the picture
    // and its y across it: (u, v) = (p.y, 1 - p.x). Turned 270: (1 - p.y, p.x). Then into the crop.
    const float sw = static_cast<float>(size.width), sh = static_cast<float>(size.height);
    const float u0 = crop.offset.x / sw, v0 = crop.offset.y / sh, cw = crop.extent.width / sw, ch = crop.extent.height / sh;
    const float pc90[6] = {u0, v0 + ch, 0.0f, -ch, cw, 0.0f};
    const float pc270[6] = {u0 + cw, v0, 0.0f, ch, -cw, 0.0f};
    vkCmdPushConstants(cmd, S.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 24, S.degrees == 90 ? pc90 : pc270);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    return true;
}

void forget_targets() {
    VkContext* c = vk();
    if (!c) return;
    for (const Target& t : S.targets) {
        vkDestroyFramebuffer(c->device, t.framebuffer, nullptr);
        vkDestroyImageView(c->device, t.view, nullptr);
    }
    S.targets.clear();
}

void turn_pixels(const uint32_t* in, uint32_t stride, uint32_t w, uint32_t h, uint32_t* out) {
    // out is h wide and w tall, written in order (it may be mapped GPU memory: never read, and slow out of order).
    // Turned 90, its (X, Y) is the bitmap's (Y, h - 1 - X); turned 270, (w - 1 - Y, X).
    if (S.degrees == 90) {
        for (uint32_t y = 0; y < w; y++)
            for (uint32_t x = 0; x < h; x++) *out++ = in[size_t{h - 1 - x} * stride + y];
    } else {
        for (uint32_t y = 0; y < w; y++)
            for (uint32_t x = 0; x < h; x++) *out++ = in[size_t{x} * stride + (w - 1 - y)];
    }
}

}  // namespace nvn::present_rotate
