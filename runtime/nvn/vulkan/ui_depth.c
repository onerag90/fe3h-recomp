// Whole-image transfers for the output-resolution UI attachments.
#include <stdlib.h>
#include <string.h>

#include "vk.h"

struct UiDepthCopy {
    VkFormat format;
    VkImageAspectFlags aspect;
    VkPipeline fill, bitplane;
    bool stencil_export;
};

static VkDescriptorSetLayout depth_copy_set;
static VkPipelineLayout depth_copy_layout;

// Map each destination texel center to the nearest source texel. UI extents fit
// the 32-bit integer products, and integer math makes the tie rule explicit.
#define DEPTH_COPY_COORDS \
    "layout(push_constant) uniform Copy { uvec2 srcSize; uvec2 dstSize; uint bit; } pc;\n" \
    "ivec2 at() { return ivec2((2u * uvec2(gl_FragCoord.xy) + 1u) * pc.srcSize / (2u * pc.dstSize)); }\n"
#define DEPTH_COPY_DEPTH \
    "layout(set=0, binding=0) uniform sampler2D depthImage;\n"
#define DEPTH_COPY_STENCIL \
    "layout(set=0, binding=1) uniform usampler2D stencilImage;\n"

static const char fill_depth[] =
    "#version 450\n" DEPTH_COPY_COORDS DEPTH_COPY_DEPTH
    "void main() { gl_FragDepth = texelFetch(depthImage, at(), 0).r; }\n";

static const char fill_depth_stencil[] =
    "#version 450\n#extension GL_ARB_shader_stencil_export : require\n"
    DEPTH_COPY_COORDS DEPTH_COPY_DEPTH DEPTH_COPY_STENCIL
    "void main() {\n"
    "    ivec2 p = at();\n"
    "    gl_FragDepth = texelFetch(depthImage, p, 0).r;\n"
    "    gl_FragStencilRefARB = int(texelFetch(stencilImage, p, 0).r);\n"
    "}\n";

static const char fill_bitplane[] =
    "#version 450\n" DEPTH_COPY_COORDS DEPTH_COPY_STENCIL
    "void main() { if ((texelFetch(stencilImage, at(), 0).r & pc.bit) == 0u) discard; }\n";

static bool depth_copy_init_layout(void) {
    if (depth_copy_layout) return true;
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 2, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &si, NULL, &depth_copy_set) != VK_SUCCESS) return false;
    VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 5 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1, .pSetLayouts = &depth_copy_set,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    if (vkCreatePipelineLayout(g_vk.dev, &pi, NULL, &depth_copy_layout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(g_vk.dev, depth_copy_set, NULL);
        return false;
    }
    return true;
}

static VkPipeline depth_copy_pipeline(VkFormat format, VkImageAspectFlags aspect, bool stencil_export, bool bitplane) {
    const char *src = bitplane ? fill_bitplane : stencil_export ? fill_depth_stencil : fill_depth;
    const char *name = bitplane ? "ui_depth_bitplane.frag" : stencil_export ? "ui_depth_export.frag" : "ui_depth.frag";
    VkShaderModule frag = vk_compile_glsl(src, STAGE_FRAGMENT, name);
    if (!frag) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = frag, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkStencilOpState face = {.passOp = VK_STENCIL_OP_REPLACE, .compareOp = VK_COMPARE_OP_ALWAYS,
                             .compareMask = 0xff, .writeMask = 0xff, .reference = 0xff};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                .depthTestEnable = !bitplane, .depthWriteEnable = !bitplane,
                                                .depthCompareOp = VK_COMPARE_OP_ALWAYS,
                                                .stencilTestEnable = bitplane || stencil_export,
                                                .front = face, .back = face};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = bitplane ? 3 : 2, .pDynamicStates = dynamic};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                         .depthAttachmentFormat = format,
                                         .stencilAttachmentFormat = aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? format : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
                                        .pInputAssemblyState = &ia, .pViewportState = &vs, .pRasterizationState = &rs,
                                        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
                                        .pDynamicState = &dy, .layout = depth_copy_layout};
    VkPipeline pipe;
    VkResult result = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe);
    vkDestroyShaderModule(g_vk.dev, frag, NULL);
    return result == VK_SUCCESS ? pipe : VK_NULL_HANDLE;
}

const UiDepthCopy *vk_ui_depth_plan(VkFormat format, VkImageAspectFlags aspect, VkFormatFeatureFlags features) {
    const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const VkFormatFeatureFlags shader = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    static const UiDepthCopy blit_copy;  // no pipelines
    static int force_planes = -1;
    if (force_planes < 0) {
        const char *value = getenv("LARECOMP_UI_DEPTH_BITPLANES");
        force_planes = value && strcmp(value, "1") == 0;
    }
    bool can_blit = (features & blit) == blit;
    if (can_blit && (!force_planes || (features & shader) != shader)) return &blit_copy;
    if (!(features & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || (features & shader) != shader) return NULL;

    // Cache both successful and failed setup. The device and launch override are fixed.
    static UiDepthCopy copies[8];
    for (unsigned i = 0; i < sizeof copies / sizeof copies[0]; i++) {
        UiDepthCopy *p = &copies[i];
        if (p->format == format && p->aspect == aspect) return p->fill ? p : can_blit ? &blit_copy : NULL;
        if (p->format != VK_FORMAT_UNDEFINED) continue;
        bool stencil = (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        *p = (UiDepthCopy){.format = format, .aspect = aspect,
                            .stencil_export = stencil && g_vk.shader_stencil_export && !force_planes};
        if (depth_copy_init_layout()) {
            p->fill = depth_copy_pipeline(format, aspect, p->stencil_export, false);
            if (p->fill && stencil && !p->stencil_export) {
                p->bitplane = depth_copy_pipeline(format, aspect, false, true);
                if (!p->bitplane) {
                    vkDestroyPipeline(g_vk.dev, p->fill, NULL);
                    p->fill = VK_NULL_HANDLE;
                }
            }
        }
        if (!p->fill) {
            LOG("[output-ui] depth VkFormat %d shader transfer setup failed\n", format);
            return can_blit ? &blit_copy : NULL;
        }
        LOG("[output-ui] depth VkFormat %d transfer: %s\n", format,
            p->stencil_export ? "shader stencil export" : p->bitplane ? "shader stencil bitplanes" : "shader depth");
        return p;
    }
    return can_blit ? &blit_copy : NULL;
}

void vk_ui_blit(TexBackend *src, TexBackend *dst, VkFilter color_filter) {
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    // Packed depth/stencil blits specify each aspect separately and always use nearest filtering.
    for (uint32_t aspect = 1; aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; aspect <<= 1) {
        if (!(src->aspect & aspect)) continue;
        VkImageBlit bl = {.srcSubresource = {aspect, 0, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int32_t)src->width, (int32_t)src->height, 1}},
                          .dstSubresource = {aspect, 0, 0, 1},
                          .dstOffsets = {{0, 0, 0}, {(int32_t)dst->width, (int32_t)dst->height, 1}}};
        vkCmdBlitImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       aspect == VK_IMAGE_ASPECT_COLOR_BIT ? color_filter : VK_FILTER_NEAREST);
    }
    vk_full_barrier(cb);
}

static VkImageView depth_copy_view(TexBackend *image, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {0};
    return vk_image_view(image, VK_IMAGE_VIEW_TYPE_2D, image->format, 0, 1, 0, 1, id, aspect);
}

bool vk_ui_depth_copy(const UiDepthCopy *plan, TexBackend *src, TexBackend *dst) {
    if (!plan->fill) {
        vk_ui_blit(src, dst, VK_FILTER_NEAREST);
        return true;
    }
    bool stencil = (plan->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    VkImageView src_depth = depth_copy_view(src, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView src_stencil = stencil ? depth_copy_view(src, VK_IMAGE_ASPECT_STENCIL_BIT) : VK_NULL_HANDLE;
    VkImageView target = depth_copy_view(dst, plan->aspect);
    if (!src_depth || (stencil && !src_stencil) || !target) return false;

    VkDescriptorSet set = vk_alloc_set(depth_copy_set);
    VkSampler nearest = vk_default_sampler(false);
    VkDescriptorImageInfo images[] = {
        {nearest, src_depth, VK_IMAGE_LAYOUT_GENERAL},
        {nearest, src_stencil, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet wr[2];
    for (uint32_t i = 0; i < (stencil ? 2u : 1u); i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &images[i]};
    vkUpdateDescriptorSets(g_vk.dev, stencil ? 2 : 1, wr, 0, NULL);

    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo depth = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = target,
                                        .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo stencil_target = depth;
    // Bitplane draws only set true bits, so start with a clean stencil attachment.
    if (plan->bitplane) {
        stencil_target.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        stencil_target.clearValue.depthStencil.stencil = 0;
    }
    VkRect2D scissor = {{0, 0}, {dst->width, dst->height}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = scissor, .layerCount = 1,
                          .pDepthAttachment = &depth, .pStencilAttachment = stencil ? &stencil_target : NULL};
    vkCmdBeginRendering(cb, &ri);
    VkViewport viewport = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_copy_layout, 0, 1, &set, 0, NULL);
    uint32_t pc[] = {src->width, src->height, dst->width, dst->height, 0};
    vkCmdPushConstants(cb, depth_copy_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, plan->fill);
    vkCmdDraw(cb, 3, 1, 0, 0);
    if (plan->bitplane) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, plan->bitplane);
        for (uint32_t bit = 1; bit <= 0x80; bit <<= 1) {
            vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, bit);
            vkCmdPushConstants(cb, depth_copy_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 4 * sizeof(uint32_t), sizeof bit, &bit);
            vkCmdDraw(cb, 3, 1, 0, 0);
        }
    }
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    return true;
}
