// Include the real replay to inspect pass state without exporting test hooks.
#include "../gfx_vk_exec.c"
#include <assert.h>
#include <sys/stat.h>
#include "sparse_vertex_spv.h"
#include "sparse_fragment_spv.h"
#include "sparse_writeback_spv.h"
#include "fetch_float_spv.h"
#include "fetch_uint_spv.h"
#include "fetch_sint_spv.h"
#include "fetch_fragment_spv.h"

extern uint64_t g_sparse_gathers;

static PFN_vkInvalidateMappedMemoryRanges dump_invalidate;
static VkDeviceMemory dump_memory[2];
static unsigned dump_invalidations;
static VkResult dump_capture_invalidate(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges) {
    for (uint32_t i = 0; i < count; i++) if (ranges[i].memory == dump_memory[0] || ranges[i].memory == dump_memory[1]) dump_invalidations++;
    return dump_invalidate(device, count, ranges);
}
static PFN_vkCreateShaderModule fetch_create_shader;
static unsigned fetch_modules;
static VkResult fetch_capture_shader(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *allocator, VkShaderModule *module) {
    char path[64]; snprintf(path, sizeof path, "vertex-fetch-%u.spv", fetch_modules++);
    FILE *f = fopen(path, "wb"); assert(f);
    assert(fwrite(ci->pCode, 1, ci->codeSize, f) == ci->codeSize); fclose(f);
    return fetch_create_shader(device, ci, allocator, module);
}
static void test_vertex_fetch(uint64_t address, uint8_t *physical) {
    static vkshader_t vs[3], fs;
    const uint32_t *code[] = {fetch_float_spv, fetch_uint_spv, fetch_sint_spv};
    const size_t sizes[] = {sizeof fetch_float_spv, sizeof fetch_uint_spv, sizeof fetch_sint_spv};
    for (int i = 0; i < 4; i++) {
        vkshader_t *s = i == 3 ? &fs : &vs[i];
        s->key = 0x5aa20001 + i; s->stage = i == 3 ? 1 : 0; s->set = i == 3;
        s->spv = (uint32_t *)(i == 3 ? fetch_fragment_spv : code[i]);
        s->nspv = (i == 3 ? sizeof fetch_fragment_spv : sizes[i]) / 4;
        s->in_locs = s->out_locs = 1;
        if (i < 3) { s->local[0] = 1; s->local[1] = i == 2; s->local[2] = i == 1; }
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, s->nspv * 4, s->spv};
        VKCHK(vkCreateShaderModule(V.dev, &ci, NULL, &s->mod));
        VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, &s->dsl));
    }
    const struct { int format, shader; uint32_t input[4], expected[4]; } cases[] = {
        {NVN_FORMAT_RGBA8UI, 2, {0xff807f00}, {0,127,128,255}},
        {NVN_FORMAT_RGBA8I, 1, {0x7f00ff80}, {0xffffff80,0xffffffff,0,127}},
        {NVN_FORMAT_RGBA8, 2, {0xff00ff00}, {0,0x3f800000,0,0x3f800000}},
        {NVN_FORMAT_RGBA8SN, 1, {0x7f007f80}, {0xbf800000,0x3f800000,0,0x3f800000}},
        {NVN_FORMAT_RGBA16F, 2, {0xc0003c00,0x38000000}, {0x3f800000,0xc0000000,0,0x3f000000}},
        {NVN_FORMAT_RGBA16UI, 2, {0xffff8000,0x007f0000}, {32768,65535,0,127}},
        {NVN_FORMAT_RGBA16I, 1, {0xffff8000,0x007f0000}, {0xffff8000,0xffffffff,0,127}},
        {NVN_FORMAT_RGBA32UI, 0, {1,0x80000000,0xffffffff,0}, {1,0x80000000,0xffffffff,0}},
        {NVN_FORMAT_RGBA32I, 0, {1,0x80000000,0xffffffff,0}, {1,0x80000000,0xffffffff,0}},
        {NVN_FORMAT_RGBA32F, 2, {0x3f800000,0xc0000000,0,0x3f000000}, {0x3f800000,0xc0000000,0,0x3f000000}},
    };
    int bad = 0; fetch_create_shader = vkCreateShaderModule; vkCreateShaderModule = fetch_capture_shader;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        memcpy(physical + 0x1400, cases[i].input, 16);
        mtl_sub_begin(); state_reset();
        S.sh[0] = &vs[cases[i].shader]; S.sh[1] = &fs;
        tex_t *t = &S.rt_col[0]; t->magic = MAGIC('T','E','X',0); t->serial = 0x5aa3;
        t->d.format = NVN_FORMAT_RGBA32UI; t->d.target = NVN_TEXTURE_TARGET_2D;
        t->d.width = t->d.height = 16; t->d.depth = t->d.levels = t->d.samples = 1;
        S.rt_has_col[0] = S.rt_n = 1; S.vp[0][2] = S.vp[0][3] = 16;
        va_st attribute = {.fmt = cases[i].format}; memcpy(&S.vattr[0], &attribute, 4);
        S.vbuf[0] = (NVNbufferRange){address + 0x1400, 16};
        p_draw d = {.prim = 4, .count = 3, .instances = 1}; draw(&d, 1, 16); vk_end_pass_land();
        VkBuffer output; VkDeviceSize off; uint8_t *bytes = vk_scratch(16 * 16 * 16, 4, &output, &off);
        VkBufferImageCopy copy = {off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, {0,0,0}, {16,16,1}};
        vk_img_barrier_all(vk_cmd()); vkCmdCopyImageToBuffer(vk_cmd(), vk_tex(t)->img, VK_IMAGE_LAYOUT_GENERAL, output, 1, &copy);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER,NULL,VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(vk_cmd(),VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&mb,0,NULL,0,NULL);
        assert(mtl_wait(mtl_sub_commit(),UINT64_MAX));
        uint32_t *actual = (uint32_t *)(bytes + (8 * 16 + 8) * 16);
        int mismatch = memcmp(actual, cases[i].expected, 16) != 0; bad += mismatch;
        printf("vertex fetch format %#x class %d: %08x %08x %08x %08x %s\n",
            cases[i].format,cases[i].shader,actual[0],actual[1],actual[2],actual[3],mismatch ? "MISMATCH" : "OK");
    }
    vkCreateShaderModule = fetch_create_shader;
    printf("vertex fetch: %d / %zu mismatches, %u variant modules\n",bad,sizeof cases / sizeof *cases,fetch_modules);
    assert(!bad);
    puts("PASS vertex fetch preserves native normalization, float bits and signed/unsigned widening");
}

void test_sparse_draw(uint64_t address, uint8_t *physical) {
    extern VkSampler vk_samp_by_id_nearest(int);
    dmsv_bind sampler_binding = {.samp = RS_ID, .samp_arg = 0};
    assert(samp_for(1, &sampler_binding, 0, 1) == vk_samp_by_id_nearest(0));
    assert(vk_samp_by_id_nearest(0) != vk_dummy_sampler());
    const float vertices[6] = {-1, -1, 3, -1, -1, 3};
    const uint16_t indices[3] = {0, 1, 2};
    const uint32_t indirect[5] = {3, 1, 0, 0, 0};
    memcpy(physical + 0x100, vertices, sizeof vertices);
    memcpy(physical + 0x1000, indices, sizeof indices);
    memcpy(physical + 0x1100, indirect, sizeof indirect);
    vkshader_t shaders[2] = {{.key = 0x5aa10001, .stage = 0, .local = {1}}, {.key = 0x5aa10002, .stage = 1, .set = 1}};
    for (int i = 0; i < 2; i++) {
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
            i ? sizeof sparse_fragment_spv : sizeof sparse_vertex_spv, i ? sparse_fragment_spv : sparse_vertex_spv};
        VKCHK(vkCreateShaderModule(V.dev, &ci, NULL, &shaders[i].mod));
        VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, &shaders[i].dsl));
    }
    mtl_sub_begin(); state_reset();
    S.sh[0] = &shaders[0]; S.sh[1] = &shaders[1];
    tex_t *target = &S.rt_col[0]; target->magic = MAGIC('T', 'E', 'X', 0); target->serial = 0x5aa1;
    target->d.format = NVN_FORMAT_RGBA8; target->d.target = NVN_TEXTURE_TARGET_2D;
    target->d.width = target->d.height = 16; target->d.depth = target->d.levels = target->d.samples = 1;
    S.rt_has_col[0] = 1; S.rt_n = 1;
    S.vp[0][2] = S.vp[0][3] = 16;
    va_st attribute = {.fmt = NVN_FORMAT_RG32F}; memcpy(&S.vattr[0], &attribute, 4);
    S.vstream[0].stride = 8; S.vbuf[0] = (NVNbufferRange){address + 0x100, sizeof vertices};
    p_draw_idx draw = {.prim = 4, .itype = 1, .ibuf = address + 0x1000, .ind = address + 0x1100};
    sparse_touch(draw.ibuf, 1); sparse_touch(draw.ind, 20);
    assert(prepare_draw(4, 1));
    // A bounded stream's later binding must not gather its pool suffix inside the pass.
    assert(S.pass_open == 1);
    assert(P_att[0].usage == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT && P_att[0].usage != P_att[0].im->usage);
    uint64_t gathers = g_sparse_gathers;
    draw_idx(&draw, 1, 20);
    assert(S.pass_open == 1 && g_sparse_gathers == gathers);
    vk_end_pass_land();
    vkimg_t *image = vk_tex(target); VkBuffer readback; VkDeviceSize offset;
    uint8_t *pixels = vk_scratch(16 * 16 * 4, 4, &readback, &offset);
    VkBufferImageCopy copy = {offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
    vk_img_barrier_all(vk_cmd()); vkCmdCopyImageToBuffer(vk_cmd(), image->img, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &copy);
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(vk_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    assert(mtl_wait(mtl_sub_commit(), UINT64_MAX));
    const uint8_t red[4] = {255, 0, 0, 255}; assert(!memcmp(pixels + (8 * 16 + 8) * 4, red, 4));
    puts("PASS actual indexed indirect replay keeps its render pass and renders the expected pixel");
    // Read the cached capture before submission, so the host can hold stale lines when the GPU overwrites it.
    mtl_sub_begin(); g_pd_state = 1; g_npd = 0; g_pd_skip = 0; g_pd_size[0] = g_pd_from[0] = 0; g_pd_frames = 1;
    S.rt_dep = *target; S.rt_dep.serial = 0x5aa4; S.rt_dep.d.format = 0x35; S.rt_has_dep = 1;
    vkimg_t *depth = vk_tex(&S.rt_dep); vk_tex_prepare(vk_cmd(),depth); vk_img_barrier_all(vk_cmd());
    VkClearDepthStencilValue dc = {.75f,0}; VkImageSubresourceRange drange = {VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT,0,1,0,1};
    vkCmdClearDepthStencilImage(vk_cmd(),depth->img,VK_IMAGE_LAYOUT_GENERAL,&dc,1,&drange); vk_img_barrier_all(vk_cmd()); depth->gpu_w = 1;
    draw_idx(&draw,1,20); vk_end_pass_land(); assert(g_npd == 2);
    VkMemoryRequirements dr; vkGetBufferMemoryRequirements(V.dev,g_pd[0].b,&dr);
    uint32_t dtype = vk_mem_type(dr.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT,0);
    printf("pass readback memory type %u flags %#x\n",dtype,V.mem.memoryTypes[dtype].propertyFlags);
    volatile uint8_t primed = 0;
    for (int k = 0; k < 2; k++) for (unsigned i = 0; i < 16*16*4; i += 64) primed ^= ((volatile uint8_t *)g_pd[k].p)[i];
    (void)primed; for (int k = 0; k < 2; k++) dump_memory[k] = g_pd[k].m;
    dump_invalidate = vkInvalidateMappedMemoryRanges; vkInvalidateMappedMemoryRanges = dump_capture_invalidate;
    mkdir("sparse-readback",0700); setenv("DM_ROOT","sparse-readback",1);
    vk_pass_dump_poll(0); uint64_t dump_fence = mtl_sub_commit(); assert(mtl_wait(dump_fence,UINT64_MAX));
    vk_pass_dump_poll(dump_fence); vkInvalidateMappedMemoryRanges = dump_invalidate;
    FILE *dump = fopen("sparse-readback/pass_01.ppm","rb"); assert(dump); char header[64];
    for (int i = 0; i < 3; i++) assert(fgets(header,sizeof header,dump));
    uint8_t rgb[16*16*3]; assert(fread(rgb,1,sizeof rgb,dump)==sizeof rgb); fclose(dump);
    printf("pass readback: invalidations %u, pixel %u %u %u\n",dump_invalidations,rgb[(8*16+8)*3],rgb[(8*16+8)*3+1],rgb[(8*16+8)*3+2]);
    assert(dump_invalidations == 2 && rgb[(8*16+8)*3] == 255 && !rgb[(8*16+8)*3+1] && !rgb[(8*16+8)*3+2]);
    dump = fopen("sparse-readback/pass_00.ppm.f32","rb"); assert(dump);
    float depths[16*16]; assert(fread(depths,1,sizeof depths,dump)==sizeof depths); fclose(dump);
    for (unsigned i = 0; i < 16*16; i++) assert(fabsf(depths[i] - .75f) < .000001f);
    S.rt_has_dep = 0;
    puts("PASS cached colour/depth capture: cache invalidation, exact PPM pixel and every D24 depth value");
    // Internal pass cuts must not exhaust a capture before the logical group finishes.
    mtl_sub_begin(); g_pd_state = 1; g_npd = 0; g_pd_groups = 1; g_pd_dirty = 0; g_pd_group = 0;
    tex_t colours[2] = {*target, *target}, next = *target;
    colours[1].serial = 0x5aa5; next.serial = 0x5aa6;
    p_set_rt rt = {.n = 2, .color = {&colours[0], &colours[1]}, .depth = &S.rt_dep};
    set_rt(&rt); S.chmask.mask = 0xf;
    vkimg_t *green = vk_tex(&colours[1]); vk_tex_prepare(vk_cmd(),green);
    VkClearColorValue gc = {{0,1,0,1}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vk_img_barrier_all(vk_cmd()); vkCmdClearColorImage(vk_cmd(),green->img,VK_IMAGE_LAYOUT_GENERAL,&gc,1,&range);
    draw_idx(&draw,1,20); vk_end_pass_land(); assert(!g_npd);
    draw_idx(&draw,1,20); vk_end_pass_land(); assert(!g_npd);
    p_set_rt final = {.n = 1, .color = {&next}}; set_rt(&final);
    assert(g_npd == 3 && g_pd[0].target == -1 && g_pd[1].target == 0 && g_pd[2].target == 1);
    assert(g_pd[0].group == 0 && g_pd[2].group == 0 && g_pd[2].serial == colours[1].serial);
    p_clear_color blue = {.index = 0, .mask = 0xf, .rgba = {0,0,1,1}}; clear_color(&blue);
    uint64_t group_fence = mtl_sub_commit(); assert(mtl_wait(group_fence,UINT64_MAX));
    assert(g_npd == 4 && g_pd[3].group == 1 && g_pd[3].serial == next.serial);
    const uint8_t expected_rgb[3][4] = {{255,0,0,255},{0,255,0,255},{0,0,255,255}};
    for (int i = 0; i < 4; i++) {
        assert(g_pd[i].fence == group_fence && g_pd[i].present == g_pd[0].present);
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,NULL,g_pd[i].m,0,VK_WHOLE_SIZE};
        VKCHK(vkInvalidateMappedMemoryRanges(V.dev,1,&mr));
        if (i) for (int k = 0; k < 256; k++) assert(!memcmp((uint8_t *)g_pd[i].p+4*k,expected_rgb[i-1],4));
    }
    vk_pass_dump_poll(group_fence); vk_pass_dump_poll(group_fence); assert(g_npd == 0 && g_pd_state == 0);
    g_pd_groups = 0; S.chmask.mask = 0xffffffffu;
    S.rt_col[0] = colours[0]; target = &S.rt_col[0]; S.rt_has_col[1] = 0; S.rt_n = 1;
    puts("PASS logical-group capture: two internal cuts, both colour targets, depth, final target and exact submission fence");
    // Capture the selected depth mip/layer, not the full image's base subresource.
    mtl_sub_begin(); g_pd_state = 1; g_npd = 0; g_pd_groups = 1; g_pd_dirty = 0;
    S.rt_dep = colours[0]; S.rt_dep.serial = 0x5aa8; S.rt_dep.d.format = 0x35;
    S.rt_dep.d.target = NVN_TEXTURE_TARGET_2D_ARRAY; S.rt_dep.d.depth = 2; S.rt_dep.d.levels = 2; S.rt_has_dep = 1;
    S.rt_has_dview = 1; S.rt_dview = (view_t){.set_levels = 1, .base_level = 1, .set_layers = 1, .min_layer = 1};
    vkimg_t *mip_depth = vk_tex(&S.rt_dep); vk_tex_prepare(vk_cmd(),mip_depth);
    VkImageSubresourceRange selected = {VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT,1,1,1,1};
    vk_img_barrier_all(vk_cmd()); vkCmdClearDepthStencilImage(vk_cmd(),mip_depth->img,VK_IMAGE_LAYOUT_GENERAL,&dc,1,&selected);
    pass_dump_depth(); assert(g_npd == 1 && g_pd[0].w == 8 && g_pd[0].h == 8 && g_pd[0].level == 1 && g_pd[0].layer == 1);
    uint64_t mip_fence = mtl_sub_commit(); assert(mtl_wait(mip_fence,UINT64_MAX));
    VkMappedMemoryRange mm = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,NULL,g_pd[0].m,0,VK_WHOLE_SIZE};
    VKCHK(vkInvalidateMappedMemoryRanges(V.dev,1,&mm));
    for (int i = 0; i < 64; i++) assert(fabsf((((uint32_t *)g_pd[0].p)[i]&0xffffff)/16777215.f - .75f) < .000001f);
    vk_pass_dump_poll(mip_fence); vk_pass_dump_poll(mip_fence); g_pd_groups = 0; S.rt_has_dview = 0;
    puts("PASS depth view capture: selected mip 1 layer 1, 8x8 and all 64 exact depth values");
    // A live depth-only override must select a different pipeline, then restore the cached original.
    S.rt_dep = colours[0]; S.rt_dep.serial = 0x5aa7; S.rt_dep.d.format = 0x35; S.rt_has_dep = 1;
    S.ds.dt = 1; S.ds.dw = 0; S.ds.df = 1; // NEVER
    g_x_nflat = 1; g_x_flat[0] = shaders[0].key;
    for (int mode = 0; mode < 3; mode++) {
        mtl_sub_begin(); g_x_nflat = 1; g_x_flat_mode[0] = mode == 1 ? 8 : 0;
        p_clear_color black = {.index = 0, .mask = 0xf}; clear_color(&black);
        draw_idx(&draw,1,20); vk_end_pass_land();
        VkBuffer rb; VkDeviceSize ro; uint8_t *rp = vk_scratch(16*16*4,4,&rb,&ro);
        VkBufferImageCopy cp = {ro,0,0,{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},{16,16,1}};
        vk_img_barrier_all(vk_cmd()); vkCmdCopyImageToBuffer(vk_cmd(),image->img,VK_IMAGE_LAYOUT_GENERAL,rb,1,&cp); pass_dump_host(vk_cmd());
        assert(mtl_wait(mtl_sub_commit(),UINT64_MAX));
        assert(rp[(8*16+8)*4] == (mode == 1 ? 255 : 0));
    }
    g_x_nflat = 0; S.ds.dt = 0; S.ds.df = 2; S.ds.dw = 1; S.rt_has_dep = 0;
    puts("PASS live depth override: original rejects, diagnostic renders, cached original rejects again");
    assert(V.has_indirect_count && vkCmdDrawIndirectCount && vkCmdDrawIndexedIndirectCount);
    dmsv_bind storage[] = {{.kind = RK_SBUF, .desc = RD_SSBO, .binding = 0, .reg = 0},
                          {.kind = RK_SBUF, .desc = RD_SSBO, .binding = 1, .reg = 1},
                          {.kind = RK_SBUF, .desc = RD_SSBO, .binding = 2, .reg = 2}};
    vkshader_t producer = {.key = 0x5aa10003, .stage = 5, .nbind = 3, .b = storage, .local = {1,1,1}};
    vk_shader_storage_writes(&producer, sparse_writeback_spv, sizeof sparse_writeback_spv / 4);
    assert(!producer.storage_write[0] && producer.storage_write[1] && producer.storage_write[2]);
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof sparse_writeback_spv, sparse_writeback_spv};
    VKCHK(vkCreateShaderModule(V.dev, &sm, NULL, &producer.mod));
    VkDescriptorSetLayoutBinding ssbos[] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                           {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                           {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 3, ssbos};
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, &producer.dsl));
    // The last three frames reuse the same virtual addresses with different GPU outputs.
    // No diagnostic readback may wait for the producer before the draw.
    const uint32_t counts[] = {0, 1, 1, 2, 5, 0, 0, 0};
    const uint32_t gpu_input[][3] = {{2, 0, 3}, {0, 3, 3}, {1, 3, 0}};
    for (int indexed = 0; indexed < 2; indexed++) for (int test = 0; test < 8; test++) {
        uint32_t first = test < 2 || test == 6 ? 3 : 0, second = test >= 5 && test != 6 ? 0 : 3;
        uint32_t args0[5] = {first, 1, 0, 0, 0}, args1[5] = {second, 1, 0, 0, 0};
        memcpy(physical + 0x1100, args0, indexed ? 20 : 16); memcpy(physical + 0x1120, args1, indexed ? 20 : 16);
        if (test >= 5) memcpy(physical + 0x1300, gpu_input[test - 5], sizeof gpu_input[0]);
        mtl_sub_begin();
        g_direct_indirect = 1;
        VkBuffer args_direct;
        VkDeviceSize args_direct_offset;
        assert(mdi_args_direct(address + 0x1100, 32 + sizeof args1, &args_direct, &args_direct_offset));
        assert(args_direct == vk_pool_of((uint64_t)(uintptr_t)physical, 1)->buf);
        assert(args_direct_offset == (uint64_t)(uintptr_t)(physical + 0x1100) -
               vk_pool_of((uint64_t)(uintptr_t)physical, 1)->lo);
        assert(!mdi_args_direct(address + 0x3ff0, 32, &args_direct, &args_direct_offset));
        assert(nvn_sparse_ranges(address + 0x2ff0, 32, NULL, NULL) == 1);
        assert(!mdi_args_direct(address + 0x2ff0, 32, &args_direct, &args_direct_offset));
        VkBuffer count_buffer; VkDeviceSize count_offset; uint64_t count_address = (uint64_t)(uintptr_t)(physical + 0x1200);
        assert(vk_buf_at(count_address, 4, &count_buffer, &count_offset));
        VkBuffer resolved; VkDeviceSize resolved_offset;
        assert(mdi_count_buffer(address + 0x1200, &resolved, &resolved_offset));
        assert(resolved == count_buffer && resolved_offset == count_offset);
        vkCmdFillBuffer(vk_cmd(), count_buffer, count_offset, 4, counts[test]); vk_gpu_wrote(count_address, 4); vk_sparse_flush();
        if (test >= 5) {
            S.sh[5] = &producer;
            S.ssbo[5][0] = (p_bind_buf){.stage = 5, .index = 0, .addr = address + 0x1300, .size = sizeof gpu_input[0]};
            S.ssbo[5][1] = (p_bind_buf){.stage = 5, .index = 1, .addr = address + 0x1200, .size = 4};
            S.ssbo[5][2] = (p_bind_buf){.stage = 5, .index = 2, .addr = address + 0x1100, .size = 32 + sizeof args1};
            p_dispatch dispatch_command = {.x = 1, .y = 1, .z = 1};
            dispatch(&dispatch_command); vk_sparse_flush();
        }
        VkClearColorValue black = {{0, 0, 0, 0}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_img_barrier_all(vk_cmd()); vkCmdClearColorImage(vk_cmd(), image->img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range); vk_img_barrier_all(vk_cmd());
        uint8_t commands[512] __attribute__((aligned(8))) = {0};
        size_t record_size = 8 + (indexed ? sizeof(p_draw_idx) : sizeof(p_draw));
        for (int i = 0; i < 2; i++) {
            uint8_t *record = commands + (i ? 256 : 0);
            op_hdr h = {indexed ? OP_DRAW_IDX : OP_DRAW, (uint32_t)record_size}; memcpy(record, &h, 8);
            if (indexed) { p_draw_idx d = {.prim = 4, .itype = 1, .instances = 1, .ibuf = address + 0x1000,
                    .ind = address + 0x1100 + i * 32, .mdi_cnt = address + 0x1200, .mdi_i = i}; memcpy(record + 8, &d, sizeof d); }
            else { p_draw d = {.prim = 4, .instances = 1, .ind = address + 0x1100 + i * 32, .mdi_cnt = address + 0x1200, .mdi_i = i}; memcpy(record + 8, &d, sizeof d); }
        }
        op_hdr jump = {OP_JUMP, 16}; memcpy(commands + record_size, &jump, 8);
        const uint8_t *tail = commands + 256; memcpy(commands + record_size + 8, &tail, 8);
        op_hdr end = {OP_END, 8}; memcpy(commands + 256 + record_size, &end, 8);
        const uint8_t *cursor = commands; uint32_t stride;
        assert(mdi_batch(&cursor, indexed, &stride) == 2 && stride == 32 && cursor == commands + 256 + record_size);
        uint64_t draws = g_vkst.draws; exec_ops(commands); assert(g_vkst.draws == draws + 1);
        vk_end_pass_land();
        uint8_t *result = vk_scratch(16 * 16 * 4, 4, &readback, &offset); copy.bufferOffset = offset;
        vk_img_barrier_all(vk_cmd()); vkCmdCopyImageToBuffer(vk_cmd(), image->img, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &copy);
        vkCmdPipelineBarrier(vk_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
        assert(mtl_wait(mtl_sub_commit(), UINT64_MAX));
        const uint8_t zero[4] = {0}; int drawn = test != 0 && test != 2 && test != 6;
        assert(!memcmp(result + (8 * 16 + 8) * 4, drawn ? red : zero, 4));
    }
    puts("PASS compute writes sparse arguments and count for consecutive frames without a wait before the draw");
    puts("PASS indexed/array indirect counts 0/1/2/over-limit: GPU-written count, padded stride, command-list jump and pixel readback");
#ifdef DM_RISE_CULL_TEST
    vk_shaders_open("rise-cull-fixture.dmsv");
    vkshader_t *culler = vk_shader(0xeeeb02284c2a5054ull, 5); assert(culler);
    const unsigned candidates[] = {0,1,31,32,33,65};
    unsigned failures = 0;
    for (unsigned c = 0; c < sizeof candidates / sizeof *candidates; c++) for (unsigned pattern = 0; pattern < 16; pattern++) {
        unsigned n = candidates[c], expected = 0;
        memset(physical + 0x2000, 0, 0x1100);
        uint32_t *meta = (uint32_t *)(physical + 0x2000), *input = (uint32_t *)(physical + 0x2100);
        meta[0] = n;
        for (unsigned i = 0; i < n; i++) {
            input[5*i] = 3; input[5*i+1] = pattern >> (i & 3) & 1; input[5*i+4] = i;
            expected += input[5*i+1];
        }
        memset(physical + 0x2800, 0xa5, 0x600); *(uint32_t *)(physical + 0x2f00) = 0xdeadbeef;
        mtl_sub_begin();
        S.sh[5] = culler;
        const uint32_t offsets[] = {0x2100,0x2000,0x2f00,0x2800}, lengths[] = {0x600,16,4,0x600};
        for (unsigned i = 0; i < 4; i++) S.ssbo[5][i] = (p_bind_buf){.stage=5,.index=i,.addr=address+offsets[i],.size=lengths[i]};
        uint32_t zero[4] = {0}; vk_sub_update(address + 0x3000, zero, sizeof zero); vk_sparse_flush();
        S.ubo[5][3] = (p_bind_buf){.stage=5,.index=3,.addr=address+0x3000,.size=16};
        VkClearColorValue black = {{0}}; VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        vk_img_barrier_all(vk_cmd()); vkCmdClearColorImage(vk_cmd(),image->img,VK_IMAGE_LAYOUT_GENERAL,&black,1,&rg);
        p_dispatch dc = {.x=1,.y=1,.z=1}; dispatch(&dc); vk_sparse_flush();
        p_draw_idx d = {.prim=4,.itype=1,.instances=1,.ibuf=address+0x1000,.ind=address+0x2800,.mdi_cnt=address+0x2f00};
        draw_idx(&d,n ? n : 1,20); vk_end_pass_land();
        VkBuffer output; VkDeviceSize off; uint8_t *bytes = vk_scratch(0x610 + 16*16*4,4,&output,&off);
        for (int i = 0; i < 2; i++) {
            VkBuffer source; VkDeviceSize so;
            assert(vk_buf_at((uint64_t)(uintptr_t)(physical + (i ? 0x2800 : 0x2f00)),i ? 0x600 : 4,&source,&so));
            VkBufferCopy cr = {so,off+(i ? 16 : 0),i ? 0x600u : 4u}; vk_img_barrier_all(vk_cmd()); vkCmdCopyBuffer(vk_cmd(),source,output,1,&cr);
        }
        VkBufferImageCopy cr = {off+0x610,0,0,{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},{16,16,1}};
        vk_img_barrier_all(vk_cmd()); vkCmdCopyImageToBuffer(vk_cmd(),image->img,VK_IMAGE_LAYOUT_GENERAL,output,1,&cr);
        vkCmdPipelineBarrier(vk_cmd(),VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,NULL,0,NULL);
        assert(mtl_wait(mtl_sub_commit(),UINT64_MAX));
        uint32_t count; memcpy(&count,bytes,4); unsigned at = 0; int exact = count == expected;
        for (unsigned i = 0; i < n; i++) if (input[5*i+1]) {
            uint32_t want[5] = {3,1,0,0,i};
            exact &= !memcmp(bytes+16+20*at++,want,sizeof want);
        }
        uint8_t clear[4] = {0}; exact &= !memcmp(bytes+0x610+(8*16+8)*4,expected ? red : clear,4);
        failures += !exact;
        if (!exact) printf("NVN culling replay mismatch n=%u pattern=%u expected=%u count=%u\n",n,pattern,expected,count);
    }
    printf("Rise NVN replay: %u / 96 mismatches\n",failures); assert(!failures);
    puts("PASS real Rise shader/reflection through NVN replay, sparse scatter, physical count and native indirect draw");
#endif
    test_vertex_fetch(address, physical);
}

#include "fragbatch_vert_spv.h"
#include "fragbatch_frag_spv.h"

void test_fragment_batch(uint64_t address, uint64_t physical) {
    const uint64_t size = 0x800000;
    dmsv_bind binding = {.kind = RK_SBUF, .desc = RD_SSBO, .flags = 4, .binding = 1, .count = 1};
    vkshader_t vs = {.key = 0x818d20e7720ecbb9ull, .stage = 0};
    vkshader_t fs = {.key = 0x1e82710e1f88d66aull, .stage = 1, .set = 1, .nbind = 1, .b = &binding};
    VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
        sizeof fragbatch_vert_spv, fragbatch_vert_spv};
    VKCHK(vkCreateShaderModule(V.dev, &si, NULL, &vs.mod));
    si.codeSize = sizeof fragbatch_frag_spv; si.pCode = fragbatch_frag_spv;
    VKCHK(vkCreateShaderModule(V.dev, &si, NULL, &fs.mod));
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, &vs.dsl));
    VkDescriptorSetLayoutBinding bi = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT};
    di.bindingCount = 1; di.pBindings = &bi;
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, &fs.dsl));
    setenv("DM_M2D_BATCH", "1", 1);
    setenv("DM_M2D_FRAGMENT_BATCH", "1", 1);
    setenv("DM_VK_SPARSE_REUSE", "1", 1);
    mtl_sub_begin(); state_reset();
    S.sh[0] = &vs; S.sh[1] = &fs;
    S.ssbo[1][0] = (p_bind_buf){.addr = address, .size = size};
    tex_t *t = &S.rt_col[0]; t->magic = MAGIC('T','E','X',0); t->serial = 0x5aa9;
    t->d.format = NVN_FORMAT_RGBA8; t->d.target = NVN_TEXTURE_TARGET_2D;
    t->d.width = t->d.height = 16; t->d.depth = t->d.levels = t->d.samples = 1;
    S.rt_has_col[0] = S.rt_n = 1; S.vp[0][2] = S.vp[0][3] = 16;
    S.sc_set = 1; S.sc = (p_scissor){0,0,8,16};
    cull_batch accepted = {0};
    assert(cull_draw_compatible(&accepted, 0, 0) && accepted.runs == 2);
    assert(!cull_draw_compatible(&accepted, physical, 4));
    assert(!cull_draw_compatible(&accepted, address, 4));
    const struct {
        op_hdr h1; p_draw first;
        op_hdr hs; p_scissor sc;
        op_hdr h2; p_draw second;
        op_hdr end;
    } cmds = {
        {OP_DRAW, 8 + sizeof(p_draw)}, {.prim = 4, .count = 3, .instances = 1},
        {OP_SCISSOR, 8 + sizeof(p_scissor)}, {8,0,8,16},
        {OP_DRAW, 8 + sizeof(p_draw)}, {.prim = 4, .count = 3, .instances = 1},
        {OP_END, 8}
    };
    _Static_assert(offsetof(typeof(cmds), h2) == 16 + sizeof(p_draw) + sizeof(p_scissor),
        "command sizes must match");
    extern uint64_t g_sparse_scatters;
    uint64_t scatters = g_sparse_scatters;
    exec_ops((const uint8_t *)&cmds);
    assert(g_sparse_scatters - scatters == 2);
    assert(mtl_wait(mtl_sub_commit(), UINT64_MAX));
    unsetenv("DM_M2D_FRAGMENT_BATCH"); unsetenv("DM_M2D_BATCH"); unsetenv("DM_VK_SPARSE_REUSE");
    puts("PASS fragment draws land two physical runs once and reject input aliases");
}
