/*
 * Creates one Vulkan pipeline, so that a RADV with radv-export.patch writes
 * its GCN code (RADV_EXPORT): pipeline MODE BINDINGS ATTRIBUTES a.spv [b.spv]
 *   MODE        comp; color, blend (dual source), depth, or nothing drawn to
 *   BINDINGS    number:type,...  s storage buffer, u uniform buffer, t texture
 *   ATTRIBUTES  location:format:offset,... (VkFormat numbers), stride first
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("%s: error %d\n", #x, r_); exit(1); } } while (0)

static VkDevice dev;

static VkShaderModule module(const char *path)
{
    static uint32_t code[1 << 18];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(code, 1, sizeof(code), f) : 0;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code };
    VkShaderModule m;

    if (!n)
        exit((printf("cannot read %s\n", path), 1));
    fclose(f);
    CK(vkCreateShaderModule(dev, &ci, NULL, &m));
    return m;
}

int main(int argc, char **argv)
{
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
    float prio = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = 1,
                                             .shaderDemoteToHelperInvocation = 1, .maintenance4 = 1 };
    VkPhysicalDeviceFeatures2 ft = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13,
                                     .features = { .fragmentStoresAndAtomics = 1, .vertexPipelineStoresAndAtomics = 1, .dualSrcBlend = 1 } };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &ft, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc };
    VkInstance inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceProperties pp;
    VkDescriptorSetLayoutBinding lb[64];
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pBindings = lb };
    VkDescriptorSetLayout dl;
    VkPipelineLayoutCreateInfo pc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dl };
    VkPipelineLayout pl;
    VkPipeline p;
    uint32_t n = 1;
    const char *mode, *s;
    int blend;

    if (argc < 5)
        return 2;
    mode = argv[1];
    blend = !strcmp(mode, "blend");
    CK(vkCreateInstance(&ic, NULL, &inst));
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n)
        exit((puts("no device"), 1));
    vkGetPhysicalDeviceProperties(pd, &pp);
    if (!strstr(pp.deviceName, "BONAIRE"))
        exit((printf("wrong device %s\n", pp.deviceName), 1));
    CK(vkCreateDevice(pd, &dc, NULL, &dev));

    for (s = argv[2]; *s && *s != '-'; s += strcspn(s, ","), s += *s == ',') {
        int b, many = 1;
        char t;

        if (sscanf(s, "%d:%c%d", &b, &t, &many) < 2)
            return 2;
        lb[lc.bindingCount++] = (VkDescriptorSetLayoutBinding){ b, t == 's' ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER :
            t == 'u' ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (uint32_t)many, VK_SHADER_STAGE_ALL, NULL };
    }
    CK(vkCreateDescriptorSetLayout(dev, &lc, NULL, &dl));
    CK(vkCreatePipelineLayout(dev, &pc, NULL, &pl));

    if (!strcmp(mode, "comp")) {
        VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
            .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                       .module = module(argv[4]), .pName = "main" } };

        CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p));
    } else {
        VkPipelineShaderStageCreateInfo st[2] = {
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = module(argv[4]), .pName = "main" },
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = module(argv[5]), .pName = "main" } };
        VkVertexInputBindingDescription vb = { 0, 0, VK_VERTEX_INPUT_RATE_VERTEX };
        VkVertexInputAttributeDescription va[16];
        VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                    .pVertexBindingDescriptions = &vb, .pVertexAttributeDescriptions = va };
        VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkViewport vp = { 0, 0, 512, 512, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { 512, 512 } };
        VkPipelineViewportStateCreateInfo vw = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                 .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
        VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1 };
        VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1 };
        VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = 1,
                                                     .depthWriteEnable = 1, .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL };
        VkPipelineColorBlendAttachmentState at = { .blendEnable = blend, .colorWriteMask = 15, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE };
        VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .pAttachments = &at };
        VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
        VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pColorAttachmentFormats = &cf,
                                             .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT };
        VkGraphicsPipelineCreateInfo g = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rc, .stageCount = 2, .pStages = st,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vw, .pRasterizationState = &rs,
            .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .layout = pl };

        cb.attachmentCount = rc.colorAttachmentCount = strcmp(mode, "depth") != 0;
        s = argv[3];
        if (*s != '-') {
            vb.stride = (uint32_t)atoi(s);
            vi.vertexBindingDescriptionCount = 1;
            for (s = strchr(s, ','); s; s = strchr(s + 1, ',')) {
                VkVertexInputAttributeDescription *a = &va[vi.vertexAttributeDescriptionCount++];
                int fmt;

                if (sscanf(s, ",%u:%d:%u", &a->location, &fmt, &a->offset) != 3)
                    return 2;
                a->binding = 0;
                a->format = (VkFormat)fmt;
            }
        }
        CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &g, NULL, &p));
    }
    return 0;
}
