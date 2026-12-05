// The runner reads both modules from the user's local bundle. No game bytes live here.
#include "gfx_vk.h"
#include <assert.h>
#include <stdio.h>
#include "rise_cull_original_spv.h"
#include "rise_cull_fixed_spv.h"

static unsigned check_culling(const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule shader;
    VKCHK(vkCreateShaderModule(V.dev, &sm, NULL, &shader));
    const VkDescriptorType types[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
    VkDescriptorSetLayoutBinding bindings[7];
    for (int i = 0; i < 7; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 7, bindings};
    VkDescriptorSetLayout dsl;
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &dl, NULL, &dsl));
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl};
    VkPipelineLayout layout;
    VKCHK(vkCreatePipelineLayout(V.dev, &pl, NULL, &layout));
    VkComputePipelineCreateInfo cp = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.layout = layout;
    cp.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_COMPUTE_BIT, shader, "main"};
    VkPipeline pipeline;
    VKCHK(vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipeline));
    const unsigned counts[] = {0, 1, 4, 31, 32, 33, 35, 64, 65};
    unsigned bad = 0;
    for (unsigned test = 0; test <= sizeof counts / sizeof *counts; test++) for (unsigned pattern = 0; pattern < 16; pattern++) {
        const int split_ranges = test == sizeof counts / sizeof *counts;
        if (split_ranges && pattern) break;
        const unsigned visible_ranges = 0x1afb;  // Four runs with the same gaps as the captured road.
        unsigned n = split_ranges ? 14 : counts[test], expected = 0;
        mtl_sub_begin();
        VkDescriptorSet set = vk_alloc_set(dsl);
        VkDescriptorBufferInfo buffers[7];
        VkWriteDescriptorSet writes[7];
        uint32_t *words[7];
        for (int i = 0; i < 7; i++) {
            buffers[i].range = 4096;
            words[i] = vk_scratch(4096, 256, &buffers[i].buffer, &buffers[i].offset);
            memset(words[i], 0, 4096);
            writes[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, i, 0, 1, types[i], NULL, &buffers[i]};
        }
        words[1][0] = n;
        words[4][0] = 0xdeadbeef;
        // Repeated four-bit patterns exercise empty, alternating and contiguous visible lanes.
        for (unsigned i = 0; i < n; i++) {
            words[2][5 * i] = split_ranges ? (i == 13 ? 87 : 768) : 3;
            words[2][5 * i + 1] = split_ranges ? (visible_ranges >> i) & 1 : (pattern >> (i & 3)) & 1;
            words[2][5 * i + 2] = split_ranges ? 850 + 768 * i : 32 * i;
            words[2][5 * i + 3] = split_ranges ? 169 : 0;
            words[2][5 * i + 4] = split_ranges ? 0 : i;
            expected += words[2][5 * i + 1] && (!split_ranges || !i || !words[2][5 * (i - 1) + 1]);
        }
        vkUpdateDescriptorSets(V.dev, 7, writes, 0, NULL);
        VkCommandBuffer cb = vk_cmd();
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        vkCmdDispatch(cb, 1, 1, 1);
        VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
        assert(mtl_wait(mtl_sub_commit(), UINT64_MAX));
        int exact = words[4][0] == expected;
        unsigned index = 0;
        for (unsigned i = 0; i < n;) {
            const uint32_t *input = words[2] + 5 * i++;
            if (!input[1]) continue;
            const uint32_t *record = words[3] + 5 * index++;
            unsigned count = input[0];
            if (split_ranges) while (i < n && words[2][5 * i + 1]) count += words[2][5 * i++];
            exact &= record[0] == count && record[1] == 1 && record[2] == input[2] && record[3] == input[3] && record[4] == input[4];
        }
        bad += !exact;
        if (!exact) printf("culling mismatch n=%u pattern=%u expected=%u count=%u\n", n, pattern, expected, words[4][0]);
    }
    vkDestroyPipeline(V.dev, pipeline, NULL);
    vkDestroyShaderModule(V.dev, shader, NULL);
    return bad;
}

void test_rise_culling(void) {
    unsigned original = check_culling(rise_cull_original_spv, sizeof rise_cull_original_spv);
    unsigned fixed = check_culling(rise_cull_fixed_spv, sizeof rise_cull_fixed_spv);
    printf("Rise compaction A/B: original %u / 145 mismatches; fixed %u / 145\n", original, fixed);
    assert(fixed == 0);
    puts("PASS Rise compaction: exact counts and argument bytes across partial and multiple warps");
}
