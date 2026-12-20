#include "scenarios.h"

#include <cstddef>
#include <cstring>

#include "shaders/smoke_bda.comp.spv.h"
#include "shaders/smoke_desc.comp.spv.h"
#include "shaders/smoke_bufstate.comp.spv.h"
#include "shaders/smoke_upro.comp.spv.h"
#include "shaders/smoke_content.frag.spv.h"
#include "shaders/smoke_load.frag.spv.h"
#include "shaders/smoke_rect.frag.spv.h"
#include "shaders/smoke_rect.vert.spv.h"
#include "shaders/smoke_xform.comp.spv.h"

namespace smoke {

Spv spv_xform() { return {smoke_xform_comp_spv, sizeof smoke_xform_comp_spv}; }
Spv spv_desc() { return {smoke_desc_comp_spv, sizeof smoke_desc_comp_spv}; }
Spv spv_upro_comp() { return {smoke_upro_comp_spv, sizeof smoke_upro_comp_spv}; }
Spv spv_bufstate_comp() { return {smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv}; }
Spv spv_bda() { return {smoke_bda_comp_spv, sizeof smoke_bda_comp_spv}; }
Spv spv_rect_vert() { return {smoke_rect_vert_spv, sizeof smoke_rect_vert_spv}; }
Spv spv_rect_frag() { return {smoke_rect_frag_spv, sizeof smoke_rect_frag_spv}; }
Spv spv_load_frag() { return {smoke_load_frag_spv, sizeof smoke_load_frag_spv}; }
Spv spv_content_frag() { return {smoke_content_frag_spv, sizeof smoke_content_frag_spv}; }

void expect_ok(const MismatchLog& m, const std::string& what) {
    if (!m.ok()) throw Fail(what + ": " + m.summary(), m.lines());
}

std::vector<uint32_t> make_input(uint64_t seed, uint32_t stream, size_t n) {
    std::vector<uint32_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = input_word(seed, stream, i);
    return v;
}

// ---- xform ------------------------------------------------------------------------------------

XformPipe make_xform(Ctx& c, const VkSpecializationInfo* spec, VkPipelineCache cache) {
    XformPipe x;
    VkDescriptorSetLayoutBinding b[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    x.dsl = c.set_layout({b[0], b[1]});
    x.pl = c.pipe_layout({x.dsl}, {{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}});
    const Spv s = spv_xform();
    x.sm = c.shader(s.data, s.bytes);
    x.pipe = c.compute_pipe(x.sm, x.pl, spec, cache);
    return x;
}

void write_xform_set(Ctx& c, VkDescriptorSet set, VkBuffer in, VkDeviceSize in_off, VkDeviceSize in_range, VkBuffer out,
                     VkDeviceSize out_off, VkDeviceSize out_range) {
    VkDescriptorBufferInfo bi[2] = {{in, in_off, in_range}, {out, out_off, out_range}};
    VkWriteDescriptorSet w[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vk.UpdateDescriptorSets(c.dev, 2, w, 0, nullptr);
}

void rec_xform(Ctx&, VkCommandBuffer cb, const XformPipe& xp, VkDescriptorSet set, uint32_t k, uint32_t n) {
    vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, xp.pipe);
    vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, xp.pl, 0, 1, &set, 0, nullptr);
    const uint32_t pc[2] = {k, n};
    vk.CmdPushConstants(cb, xp.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vk.CmdDispatch(cb, (n + 63) / 64, 1, 1);
}

// ---- rect -------------------------------------------------------------------------------------

RectPipe make_rect_pipe(Ctx& c, VkFormat fmt, VkRenderPass rp, const Spv* frag) {
    RectPipe r;
    const Spv v = spv_rect_vert(), f = frag ? *frag : spv_rect_frag();
    r.vs = c.shader(v.data, v.bytes);
    r.fs = c.shader(f.data, f.bytes);
    r.pl = c.pipe_layout({}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32}});

    VkPipelineShaderStageCreateInfo st[2]{};
    st[0] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = r.vs;
    st[0].pName = "main";
    st[1] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = r.fs;
    st[1].pName = "main";
    auto vi = sinit<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto ia = sinit<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto vp = sinit<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    auto rs = sinit<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    auto ms = sinit<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    auto cb = sinit<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto ds = sinit<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    auto ri = sinit<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &fmt;

    auto gi = sinit<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    if (!rp) gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = r.pl;
    gi.renderPass = rp;
    gi.subpass = 0;
    VkPipeline p = VK_NULL_HANDLE;
    VKCHK(vk.CreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &p));
    Ctx* cp = &c;
    r.pipe = c.own(p, [cp](VkPipeline h) { vk.DestroyPipeline(cp->dev, h, nullptr); });
    return r;
}

void rec_rect(Ctx&, VkCommandBuffer cb, const RectPipe& rp, uint32_t w, uint32_t h, const Rect& px, const float rgba[4]) {
    vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, rp.pipe);
    const VkViewport vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {w, h}};
    vk.CmdSetViewport(cb, 0, 1, &vp);
    vk.CmdSetScissor(cb, 0, 1, &sc);
    float pc[8];
    rect_to_ndc(px, static_cast<int>(w), static_cast<int>(h), pc);
    for (int i = 0; i < 4; ++i) pc[4 + i] = rgba[i];
    vk.CmdPushConstants(cb, rp.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vk.CmdDraw(cb, 6, 1, 0, 0);
}

Res<VkRenderPass> make_color_rp(Ctx& c, VkFormat fmt, VkImageLayout final_layout) {
    VkAttachmentDescription ad{};
    ad.format = fmt;
    ad.samples = VK_SAMPLE_COUNT_1_BIT;
    ad.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    ad.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ad.finalLayout = final_layout;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    auto ci = sinit<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    ci.attachmentCount = 1;
    ci.pAttachments = &ad;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    ci.dependencyCount = 1;
    ci.pDependencies = &dep;
    VkRenderPass rp = VK_NULL_HANDLE;
    VKCHK(vk.CreateRenderPass(c.dev, &ci, nullptr, &rp));
    Ctx* cp = &c;
    return c.own(rp, [cp](VkRenderPass h) { vk.DestroyRenderPass(cp->dev, h, nullptr); });
}

Res<VkFramebuffer> make_fb(Ctx& c, VkRenderPass rp, VkImageView v, uint32_t w, uint32_t h) {
    auto fi = sinit<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
    fi.renderPass = rp;
    fi.attachmentCount = 1;
    fi.pAttachments = &v;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VKCHK(vk.CreateFramebuffer(c.dev, &fi, nullptr, &fb));
    Ctx* cp = &c;
    return c.own(fb, [cp](VkFramebuffer f) { vk.DestroyFramebuffer(cp->dev, f, nullptr); });
}

}  // namespace smoke

namespace smoke {

void compare_words(MismatchLog& m, const std::string& label, const uint32_t* exp, const uint32_t* got, size_t n) {
    if (std::memcmp(exp, got, n * sizeof(uint32_t)) == 0) {
        m.check(label, 0, 0);  // count the comparison
        return;
    }
    for (size_t i = 0; i < n; ++i)
        if (exp[i] != got[i]) m.check(label + "[" + std::to_string(i) + "]", exp[i], got[i]);
}

}  // namespace smoke
