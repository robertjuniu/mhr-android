// Links the actual Android host objects; all test bytes and shaders are synthetic.
#include "gfx_vk.h"
#include "nvn_dirty.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include "sparse_indirect_spv.h"
#include "sparse_texel_spv.h"
#include "sparse_texel_write_spv.h"
#include "sparse_image_spv.h"
#include "sparse_image_write_spv.h"

static NVNboolean (*h_nvnMemoryPoolInitialize)(NVNmemoryPool *, const NVNmemoryPoolBuilder *);
static NVNboolean (*h_nvnMemoryPoolMapVirtual)(NVNmemoryPool *, int, const NVNmappingRequest *);
static NVNbufferAddress (*h_nvnMemoryPoolGetBufferAddress)(const NVNmemoryPool *);
typedef struct { const char *name; void *fn; } implementation;
extern const implementation __start_swnvn[], __stop_swnvn[];
static void *nvn_function(const char *name) {
    for (const implementation *p = __start_swnvn; p < __stop_swnvn; p++) if (!strcmp(p->name, name)) return p->fn;
    abort();
}
extern void vk_gpu_wrote(uint64_t, uint64_t);
extern int vk_gpu_pending(uint64_t, uint64_t);
extern void vk_cmd_split(void);
extern VkBufferView vk_tbuf_view(const tex_t *, int);
extern void vk_sub_update(uint64_t, const void *, uint64_t);
extern void crash_install(void);
extern uint64_t g_sparse_gathers;
typedef struct { NVNmemoryPool *phys; int64_t poff, voff; uint64_t size; int32_t storage_class, pad; } request;
static NVNmemoryPool virtual_pool, physical[3];
static uint8_t *cpu[3];
static uint64_t base;
static int calls;
extern pthread_mutex_t g_sub_mu;   // globalized in a test-only copy of hle_nvn.o
static _Atomic int map_started, map_finished;
static int count_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) {
    (void)va; (void)pa; (void)n; (void)ctx; calls++; return 0;
}
static void map(int pool, uint64_t poff, uint64_t voff, uint64_t size) {
    request r = {pool < 0 ? NULL : &physical[pool], (int64_t)poff, (int64_t)voff, size, 0, 0};
    assert(h_nvnMemoryPoolMapVirtual(&virtual_pool, 1, (const NVNmappingRequest *)&r));
}
static void *map_thread(void *unused) {
    (void)unused; atomic_store(&map_started, 1);
    map(0, 0x7000, 0x10000, 0x1000);
    atomic_store(&map_finished, 1); return NULL;
}
static void host_barrier(void) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(vk_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static void finish(void) {
    vk_sparse_flush(); host_barrier();
    uint64_t f = mtl_sub_commit(); assert(mtl_wait(f, UINT64_MAX));
}
static void read_gpu(uint64_t addr, uint64_t n, void *output) {
    mtl_sub_begin();
    VkBuffer src, dst; VkDeviceSize so, off;
    assert(vk_buf_at(addr, n, &src, &so));
    void *bytes = vk_scratch(n, 4, &dst, &off);
    vk_img_barrier_all(vk_cmd());
    VkBufferCopy c = {so, off, n}; vkCmdCopyBuffer(vk_cmd(), src, dst, 1, &c);
    finish(); memcpy(output, bytes, n);
}
static VkPipeline compute_pipeline(VkPipelineLayout *layout, VkDescriptorSetLayout *dsl, int mode) {
    const uint32_t *code = mode == 4 ? sparse_image_write_spv : mode == 3 ? sparse_image_spv : mode == 2 ? sparse_texel_write_spv : mode == 1 ? sparse_texel_spv : sparse_indirect_spv;
    size_t size = mode == 4 ? sizeof sparse_image_write_spv : mode == 3 ? sizeof sparse_image_spv : mode == 2 ? sizeof sparse_texel_write_spv : mode == 1 ? sizeof sparse_texel_spv : sizeof sparse_indirect_spv;
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule shader; VKCHK(vkCreateShaderModule(V.dev, &sm, NULL, &shader));
    VkDescriptorSetLayoutBinding binds[2] = {{0, mode == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : mode == 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : mode == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : mode == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, mode ? 2u : 1u, binds};
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &di, NULL, dsl));
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, dsl};
    VKCHK(vkCreatePipelineLayout(V.dev, &li, NULL, layout));
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.layout = *layout; ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main"};
    VkPipeline pipeline; VKCHK(vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipeline));
    vkDestroyShaderModule(V.dev, shader, NULL); return pipeline;
}
static void compute_bind(VkPipeline pipeline, VkPipelineLayout layout, VkDescriptorSetLayout dsl, VkBuffer buffer, VkDeviceSize off) {
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorBufferInfo bi = {buffer, off, 16};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi};
    vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
    vk_img_barrier_all(vk_cmd());
    vkCmdBindPipeline(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
}
static void texel_read(tex_t *texture, int storage, uint32_t output[4]) {
    VkPipelineLayout layout; VkDescriptorSetLayout dsl;
    VkPipeline pipeline = compute_pipeline(&layout, &dsl, storage ? 2 : 1);
    mtl_sub_begin();
    VkBufferView view = vk_tbuf_view(texture, storage); assert(view);
    VkBuffer buffer; VkDeviceSize off; void *bytes = vk_scratch(16, 256, &buffer, &off);
    VkDescriptorSet set = vk_alloc_set(dsl); VkDescriptorBufferInfo bi = {buffer, off, 16};
    VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &view},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi}};
    vkUpdateDescriptorSets(V.dev, 2, writes, 0, NULL); vk_img_barrier_all(vk_cmd());
    vkCmdBindPipeline(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(vk_cmd(), 1, 1, 1); finish(); memcpy(output, bytes, 16);
    vkDestroyPipeline(V.dev, pipeline, NULL);
    PFN_vkDestroyPipelineLayout destroy_layout = (PFN_vkDestroyPipelineLayout)vkGetDeviceProcAddr(V.dev, "vkDestroyPipelineLayout");
    PFN_vkDestroyDescriptorSetLayout destroy_set_layout = (PFN_vkDestroyDescriptorSetLayout)vkGetDeviceProcAddr(V.dev, "vkDestroyDescriptorSetLayout");
    destroy_layout(V.dev, layout, NULL); destroy_set_layout(V.dev, dsl, NULL);
}
static PFN_vkCreateSampler real_create_sampler;
static int point_sampler_created;
static VkResult capture_sampler(VkDevice device, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *allocator, VkSampler *sampler) {
    assert(ci->minFilter == VK_FILTER_NEAREST && ci->magFilter == VK_FILTER_NEAREST && ci->mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
    point_sampler_created++; return real_create_sampler(device, ci, allocator, sampler);
}
static void image_array_read(void) {
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = 0x5aa2};
    t.d.target = NVN_TEXTURE_TARGET_1D_ARRAY; t.d.format = NVN_FORMAT_R32UI;
    t.d.width = 4; t.d.height = 3; t.d.depth = t.d.levels = t.d.samples = 1; t.d.flags = NVN_TEXTURE_FLAGS_IMAGE;
    for (int storage = 0; storage < 2; storage++) {
        VkPipelineLayout layout; VkDescriptorSetLayout dsl; VkPipeline pipeline = compute_pipeline(&layout, &dsl, storage ? 4 : 3);
        mtl_sub_begin(); vkimg_t *image; VkImageView view = vk_tex_view(&t, NULL, 1, 1, 0, &image);
        assert(view && image->vtype == VK_IMAGE_VIEW_TYPE_2D_ARRAY && image->w == 4 && image->h == 1 && image->layers == 3);
        VkBuffer upload; VkDeviceSize upload_offset; uint32_t *input = vk_scratch(48, 4, &upload, &upload_offset);
        for (int i = 0; i < 12; i++) input[i] = i + 1;
        VkBufferImageCopy copy = {upload_offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 3}, {0, 0, 0}, {4, 1, 1}};
        vk_img_barrier_all(vk_cmd()); vkCmdCopyBufferToImage(vk_cmd(), upload, image->img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy); vk_img_barrier_all(vk_cmd());
        VkSampler sampler = VK_NULL_HANDLE;
        if (!storage) {
            extern VkSampler vk_samp_by_id_nearest(int);
            real_create_sampler = vkCreateSampler; vkCreateSampler = capture_sampler; sampler = vk_samp_by_id_nearest(0); vkCreateSampler = real_create_sampler;
            assert(sampler && point_sampler_created == 1);
        }
        VkBuffer output; VkDeviceSize off; uint32_t *bytes = vk_scratch(16, 256, &output, &off);
        VkDescriptorSet set = vk_alloc_set(dsl); VkDescriptorBufferInfo bi = {output, off, 16};
        VkDescriptorImageInfo ii = {sampler, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi}};
        vkUpdateDescriptorSets(V.dev, 2, writes, 0, NULL); vkCmdBindPipeline(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(vk_cmd(), VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL); vkCmdDispatch(vk_cmd(), 1, 1, 1);
        finish(); uint32_t expected[4] = {10, 4, 1, 3}; assert(!memcmp(bytes, expected, sizeof expected));
        vkDestroyPipeline(V.dev, pipeline, NULL);
    }
    mtl_sub_begin(); assert(vk_dummy_view(0, 1, 0, 0, 0)); finish();
    puts("PASS NVN 1D-array sampled/storage as one-row 2D-array: exact texel, dimensions, layers, nearest fallback and native 1D dummy");
}
static void sparse_texture_generation(void) {
    extern uint64_t nvn_sparse_gen(void), g_pkg_n;
    const uint64_t offset = 0x500000;
    uint32_t expected[4] = {11, 22, 33, 44};
    memcpy(cpu[0] + 0xe000, expected, sizeof expected);
    map(0, 0xe000, offset, 0x1000);
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = 0x5aa3,
        .pool = &virtual_pool, .off = offset, .mem = (void *)(uintptr_t)(base + offset)};
    t.d.target = NVN_TEXTURE_TARGET_2D; t.d.format = NVN_FORMAT_R32UI;
    t.d.width = 4; t.d.height = t.d.depth = t.d.levels = t.d.samples = 1;
    t.d.flags = NVN_TEXTURE_FLAGS_LINEAR; t.L.size = 0x1000;
    for (int phase = 0; phase < 4; phase++) {
        if (phase == 1) map(0, 0xf000, offset + 0x10000, 0x1000);
        if (phase == 2) {
            for (int i = 0; i < 4; i++) expected[i] += 100;
            memcpy(cpu[1] + 0xe000, expected, sizeof expected);
            map(1, 0xe000, offset, 0x1000);
        }
        if (phase == 3) {
            for (int i = 0; i < 4; i++) expected[i] += 100;
            memcpy(cpu[1] + 0xe000, expected, sizeof expected);
        }
        uint64_t uploads = g_pkg_n;
        mtl_sub_begin(); vkimg_t *image = vk_tex(&t); assert(image);
        assert(image->pkg_vgen == nvn_sparse_gen());
        if (phase == 1) assert(g_pkg_n == uploads);
        VkBuffer output; VkDeviceSize off; void *bytes = vk_scratch(16, 16, &output, &off);
        VkBufferImageCopy copy = {off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 1, 1}};
        vk_img_barrier_all(vk_cmd());
        vkCmdCopyImageToBuffer(vk_cmd(), image->img, VK_IMAGE_LAYOUT_GENERAL, output, 1, &copy);
        finish(); assert(!memcmp(bytes, expected, sizeof expected));
    }
    puts("PASS sparse texture validation advances unchanged generation and preserves remap/CPU texels");
}

static void test_write_history(void) {
    const uint64_t address = base + 0x500000;
    const uint64_t source = (uint64_t)(uintptr_t)(cpu[0] + 0x8000);
    const uint64_t unrelated = (uint64_t)(uintptr_t)(cpu[1] + 0x2000);
    map(0, 0x8000, 0x500000, 0x1000);
    setenv("DM_VK_SPARSE_REUSE", "1", 1);
    for (int mode = 0; mode < 2; mode++) {
        setenv("DM_M2D_WRITE_HISTORY", mode ? "1" : "0", 1);
        uint32_t expected;
        read_gpu(source, 4, &expected);
        mtl_sub_begin();
        uint64_t before = g_sparse_gathers;
        VkBuffer input, changes, output;
        VkDeviceSize from, changed, to;
        assert(vk_buf_at(address, 4, &input, &from));
        assert(vk_buf_at(unrelated, 0x1000, &changes, &changed));
        for (unsigned i = 0; i < 300; i++) {
            vkCmdFillBuffer(vk_cmd(), changes, changed + i * 8, 4, i);
            vk_gpu_wrote(unrelated + i * 8, 4);
            vk_sparse_flush();
        }
        assert(vk_buf_at(address, 4, &input, &from));
        assert(g_sparse_gathers - before == (mode ? 1u : 2u));
        uint32_t *bytes = vk_scratch(8, 4, &output, &to);
        vk_img_barrier_all(vk_cmd());
        VkBufferCopy copy = {from, to, 4};
        vkCmdCopyBuffer(vk_cmd(), input, output, 1, &copy);
        VkBuffer physical; VkDeviceSize off;
        assert(vk_buf_at(source, 4, &physical, &off));
        const uint32_t marker = 0xabcdef00u + mode;
        vk_img_barrier_all(vk_cmd());
        assert(!vk_gpu_pending(source, 4));
        vkCmdFillBuffer(vk_cmd(), physical, off, 4, marker);
        vk_gpu_wrote(source, 4);
        assert(vk_gpu_pending(source, 4));
        vk_sparse_flush();
        assert(vk_buf_at(address, 4, &input, &from));
        assert(g_sparse_gathers - before == (mode ? 2u : 3u));
        copy = (VkBufferCopy){from, to + 4, 4};
        vkCmdCopyBuffer(vk_cmd(), input, output, 1, &copy);
        finish();
        assert(!vk_gpu_pending(source, 4));
        assert(bytes[0] == expected && bytes[1] == marker);
    }
    unsetenv("DM_M2D_WRITE_HISTORY"); unsetenv("DM_VK_SPARSE_REUSE");
    puts("PASS sparse write history avoids unrelated regather and still updates exact bytes after an alias write");
}

int main(void) {
    setbuf(stdout, NULL); setenv("DM_VK_NOPREWARM", "1", 1);
    h_nvnMemoryPoolInitialize = nvn_function("nvnMemoryPoolInitialize");
    h_nvnMemoryPoolMapVirtual = nvn_function("nvnMemoryPoolMapVirtual");
    h_nvnMemoryPoolGetBufferAddress = nvn_function("nvnMemoryPoolGetBufferAddress");
    crash_install();
    vk_init();
    uint8_t *storage = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(storage != MAP_FAILED);
    for (int k = 0; k < 2; k++) {
        cpu[k] = storage + k * 0x10000;
        for (unsigned i = 0; i < 0x10000; i++) cpu[k][i] = (uint8_t)(i * 13 + k * 71 + (i >> 12));
        mtl_pool_add(cpu[k], 0x10000);
        nvn_dirty_add_range(cpu[k], 0x10000);
        *(pool_t *)&physical[k] = (pool_t){MAGIC('P','O','O','L'), 0x124, cpu[k], 0x10000};
    }
    NVNmemoryPoolBuilder builder;
    memset(&builder, 0, sizeof builder);
    *(pool_builder_t *)&builder = (pool_builder_t){NULL, NULL, 64ull << 30, 0x221};
    assert(h_nvnMemoryPoolInitialize(&virtual_pool, &builder));
    base = h_nvnMemoryPoolGetBufferAddress(&virtual_pool);
    uint8_t actual[0x4000], expected[0x4000];
    read_gpu((uint64_t)(uintptr_t)cpu[0] + 260, 2048, actual);
    assert(!memcmp(actual, cpu[0] + 260, 2048));
    puts("PASS ordinary physical buffers remain unchanged");

    map(0, 0, 0, 0x2000);
    void *host_buffer; uint64_t host_offset;
    assert(!mtl_addr(base, 0x1000, &host_buffer, &host_offset));
    assert(mtl_addr((uint64_t)(uintptr_t)cpu[0] + 260, 16, &host_buffer, &host_offset) && host_offset == 260);
    read_gpu(base, 0x2000, actual); assert(!memcmp(actual, cpu[0], 0x2000));
    puts("PASS fully mapped buffer: GPU bytes match physical storage");

    request batch[2] = {{&physical[1], 0x3000, 0x2000, 0x1000, 0, 0}, {&physical[0], 0x6000, 0x3000, 0x1000, 0, 0}};
    assert(h_nvnMemoryPoolMapVirtual(&virtual_pool, 2, (const NVNmappingRequest *)batch));
    memcpy(expected, cpu[0], 0x2000); memcpy(expected + 0x2000, cpu[1] + 0x3000, 0x1000); memcpy(expected + 0x3000, cpu[0] + 0x6000, 0x1000);
    read_gpu(base, sizeof actual, actual); assert(!memcmp(actual, expected, sizeof actual));
    puts("PASS multiple pools, non-contiguous offsets and multi-request MapVirtual");

    cpu[1][0x325f] ^= 0x4b;
    cpu[0][0x6201] ^= 0xa3;
    expected[0x225f] = cpu[1][0x325f];
    expected[0x3201] = cpu[0][0x6201];
    read_gpu(base, sizeof actual, actual);
    assert(!memcmp(actual, expected, sizeof actual));
    puts("PASS disjoint physical updates between submissions preserve the full virtual snapshot");

    map(0, 0xf000, 0x8000, 0x1000); map(1, 0, 0x9000, 0x1000);
    read_gpu(base + 0x8000, 0x2000, actual);
    assert(!memcmp(actual, cpu[0] + 0xf000, 0x1000) && !memcmp(actual + 0x1000, cpu[1], 0x1000));
    puts("PASS contiguous CPU addresses crossing distinct physical VkBuffers");

    cpu[0][0x123] ^= 0x5a; expected[0x123] = cpu[0][0x123];
    read_gpu(base + 260, 2048, actual); assert(!memcmp(actual, expected + 260, 2048));
    puts("PASS CPU update after first read and unaligned-to-descriptor offset");

    mtl_sub_begin();
    VkBuffer cached; VkDeviceSize cached_off;
    assert(vk_buf_at(base + 512, 256, &cached, &cached_off));
    uint64_t gathers = g_sparse_gathers; vk_sparse_flush();
    assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers);
    vk_sparse_flush();
    if (vk_pool_of((uint64_t)(uintptr_t)cpu[0], 1)->zero_copy) {
        vk_cmd_split(); VKCHK(vkQueueWaitIdle(V.q));
        cpu[0][513] ^= 0x31; expected[513] = cpu[0][513];
        assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers + 1);
    }
    finish();
    read_gpu(base + 512, 256, actual); assert(!memcmp(actual, cpu[0] + 512, 256));
    puts("PASS unchanged-read reuse and CPU dirty-page invalidation");

    if (vk_pool_of((uint64_t)(uintptr_t)cpu[0], 1)->zero_copy) {
        mtl_sub_begin(); assert(vk_buf_at(base, 0x2000, &cached, &cached_off));
        gathers = g_sparse_gathers; vk_sparse_flush(); vk_cmd_split(); VKCHK(vkQueueWaitIdle(V.q));
        cpu[0][0x1100] ^= 0x29; expected[0x1100] = cpu[0][0x1100];
        assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers + 1);
        assert(vk_buf_at(base, 0x2000, &cached, &cached_off) && g_sparse_gathers == gathers + 2);
        finish(); read_gpu(base, 0x2000, actual); assert(!memcmp(actual, cpu[0], 0x2000));
        puts("PASS a clean subrange cannot hide a dirty page in a wider cached binding");
    }

    uint32_t uniform_words[4] = {11, 22, 33, 44};
    mtl_sub_begin(); assert(vk_buf_at(base + 512, 256, &cached, &cached_off));
    gathers = g_sparse_gathers; vk_sparse_flush();
    vk_sub_update((uint64_t)(uintptr_t)cpu[1] + 0x8000, uniform_words, sizeof uniform_words); vk_sparse_flush();
    assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers); vk_sparse_flush();
    vk_sub_update((uint64_t)(uintptr_t)cpu[0] + 512, uniform_words, sizeof uniform_words); vk_sparse_flush();
    assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers + 1); vk_sparse_flush();
    gathers = g_sparse_gathers;
    for (unsigned i = 0; i < 300; i++) { vk_sub_update((uint64_t)(uintptr_t)cpu[1] + 0x4000 + i * 32, uniform_words, sizeof uniform_words); vk_sparse_flush(); }
    assert(vk_buf_at(base + 512, 256, &cached, &cached_off) && g_sparse_gathers == gathers + 1);
    finish(); read_gpu(base + 512, sizeof uniform_words, actual); assert(!memcmp(actual, uniform_words, sizeof uniform_words));
    memcpy(expected + 512, uniform_words, sizeof uniform_words);
    puts("PASS GPU write-range invalidation ignores unrelated uniforms and handles history overflow");

    const char *reuse = getenv("DM_VK_SPARSE_REUSE");
    int reuse_was_enabled = reuse && atoi(reuse);
    setenv("DM_VK_SPARSE_REUSE", "1", 1);
    map(0, 0xa000, 0x10000, 0x1000);
    map(1, 0xb000, 0x11000, 0x1000);
    map(0, 0xa000, 0x12000, 0x1000);
    mtl_sub_begin();
    assert(vk_buf_at(base + 0x10000, 0x2000, &cached, &cached_off)); vk_sparse_flush();
    assert(vk_buf_at(base + 0x12000, 0x1000, &cached, &cached_off)); vk_sparse_flush();
    vk_sub_update(base + 0x10000 + 512, uniform_words, sizeof uniform_words); vk_sparse_flush();
    gathers = g_sparse_gathers;
    assert(vk_buf_at(base + 0x10000, 0x2000, &cached, &cached_off) && g_sparse_gathers == gathers); vk_sparse_flush();
    assert(vk_buf_at(base + 0x12000, 0x1000, &cached, &cached_off) && g_sparse_gathers == gathers + 1);
    finish();
    read_gpu(base + 0x12000 + 512, sizeof uniform_words, actual);
    assert(!memcmp(actual, uniform_words, sizeof uniform_words));
    if (!reuse_was_enabled) unsetenv("DM_VK_SPARSE_REUSE");
    puts("PASS own scatter reuses a multi-pool snapshot and refreshes a different virtual alias");

    map(0, 0, 0x20000, 0x10000);
    mtl_sub_begin();
    for (unsigned i = 0; i < 128; i++) { assert(vk_buf_at(base + 0x20000 + i * 256, 16, &cached, &cached_off)); vk_sparse_flush(); }
    assert(vk_buf_at(base + 0x20000, 16, &cached, &cached_off));
    for (unsigned i = 128; i < 132; i++) assert(vk_buf_at(base + 0x20000 + i * 256, 16, &cached, &cached_off));
    gathers = g_sparse_gathers;
    assert(vk_buf_at(base + 0x20000, 16, &cached, &cached_off) && g_sparse_gathers == gathers);
    finish(); puts("PASS cache saturation preserves all ranges pinned by the current draw");

    map(1, 0x5000, 0x1000, 0x1000); memcpy(expected + 0x1000, cpu[1] + 0x5000, 0x1000);
    read_gpu(base, sizeof actual, actual); assert(!memcmp(actual, expected, sizeof actual));
    puts("PASS remap invalidates materialized storage and preserves neighboring bytes");

    map(-1, 0, 0x2000, 0x1000);
    calls = 0; assert(nvn_sparse_ranges(base, 0x4000, count_range, NULL) == -1 && calls == 0);
    assert(!vk_pool_of(base, 0x4000));
    assert(nvn_sparse_ranges(base + (64ull << 30) - 16, 32, NULL, NULL) == -1);
    assert(nvn_sparse_ranges(base, UINT64_MAX, NULL, NULL) == -1);
    assert(!vk_pool_of(base, UINT64_MAX));
    request bad = {&physical[0], 0, INT64_MAX, UINT64_MAX, 0, 0};
    assert(!h_nvnMemoryPoolMapVirtual(&virtual_pool, 1, (const NVNmappingRequest *)&bad));
    puts("PASS holes, pool bounds, overflow and atomic validation before callbacks");
    map(1, 0x3000, 0x2000, 0x1000);

    pthread_mutex_lock(&g_sub_mu);   // the same lock submit_now holds during real replay
    pthread_t thread; assert(!pthread_create(&thread, NULL, map_thread, NULL));
    while (!atomic_load(&map_started)) usleep(100);
    usleep(50000);
    assert(!atomic_load(&map_finished));
    pthread_mutex_unlock(&g_sub_mu); assert(!pthread_join(thread, NULL));
    assert(atomic_load(&map_finished));
    read_gpu(base + 0x10000, 0x1000, actual); assert(!memcmp(actual, cpu[0] + 0x7000, 0x1000));
    puts("PASS synchronous replay excludes concurrent MapVirtual until recording ends");

    VkPipelineLayout layout; VkDescriptorSetLayout dsl;
    VkPipeline pipeline = compute_pipeline(&layout, &dsl, 0);
    uint32_t args[3] = {3, 1, 1}; memcpy(cpu[0] + 260, args, sizeof args);
    mtl_sub_begin();
    VkBuffer indirect, output; VkDeviceSize io, oo;
    assert(vk_buf_at(base + 260, 12, &indirect, &io));
    uint32_t *words = vk_scratch(16, 256, &output, &oo);
    for (int i = 0; i < 4; i++) words[i] = 0xdeadbeef;
    compute_bind(pipeline, layout, dsl, output, oo);
    vkCmdDispatchIndirect(vk_cmd(), indirect, io); finish();
    assert(words[0] == 113 && words[1] == 114 && words[2] == 115 && words[3] == 0xdeadbeef);
    puts("PASS vkCmdDispatchIndirect consumes the exact virtual argument offset");

    uint8_t preserved[4]; memcpy(preserved, cpu[1] + 0x300c, 4);
    mtl_sub_begin();
    VkBuffer target, readback; VkDeviceSize to, ro;
    assert(vk_buf_at(base + 0x2000, 16, &target, &to));
    compute_bind(pipeline, layout, dsl, target, to);
    vkCmdDispatch(vk_cmd(), 3, 1, 1); vk_gpu_wrote(base + 0x2000, 16); vk_sparse_flush();
    assert(vk_buf_at(base + 0x2000, 16, &target, &to));
    uint32_t *copy = vk_scratch(16, 4, &readback, &ro);
    vk_img_barrier_all(vk_cmd()); VkBufferCopy c = {to, ro, 16}; vkCmdCopyBuffer(vk_cmd(), target, readback, 1, &c);
    finish(); assert(copy[0] == 113 && copy[1] == 114 && copy[2] == 115);
    assert(!memcmp(cpu[1] + 0x3000, copy, 12));
    assert(!memcmp(cpu[1] + 0x300c, preserved, 4));
    read_gpu(base + 0x2000, 16, actual); assert(!memcmp(actual, copy, 12));
    puts("PASS GPU producer, scatter to physical storage and gather in same/next submission");

    uint32_t update[4] = {0x12345678, 0xa5a5a5a5, 0xfeedabcd, 0x76543210};
    mtl_sub_begin(); vk_sub_update(base + 0x280, update, sizeof update); finish();
    read_gpu(base + 0x280, sizeof update, actual); assert(!memcmp(actual, update, sizeof update));
    puts("PASS inline uniform update reaches virtual and physical buffer storage");

    tex_t texture = {0}; texture.mem = (void *)(uintptr_t)(base + 512); texture.d.format = NVN_FORMAT_R32UI; texture.d.width = 4;
    uint32_t texels[5] = {21, 22, 23, 24, 25}, texel_output[4];
    mtl_sub_begin(); vk_sub_update((uint64_t)(uintptr_t)cpu[0] + 512, texels, sizeof texels); finish();
    texel_read(&texture, 0, texel_output); assert(!memcmp(texel_output, texels, 16));
    texels[0] = 31;
    mtl_sub_begin(); vk_sub_update((uint64_t)(uintptr_t)cpu[0] + 512, texels, sizeof texels); finish();
    texel_read(&texture, 0, texel_output); assert(!memcmp(texel_output, texels, 16));
    texture.mem = (void *)(uintptr_t)(base + 516);
    texel_read(&texture, 0, texel_output); assert(!memcmp(texel_output, texels + 1, 16));
    texture.mem = (void *)(uintptr_t)(base + 512);
    texel_read(&texture, 1, texel_output); assert(!memcmp(texel_output, texels, 16));
    for (int i = 0; i < 4; i++) texels[i] += 100;
    read_gpu(base + 512, 16, actual); assert(!memcmp(actual, texels, 16));
    puts("PASS cached/misaligned sampled texels and storage texel writes use current GPU bytes");

    const uint64_t large_size = 0x136f000, large_offset = 0x1000000;
    cpu[2] = mmap(NULL, 0x2000000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(cpu[2] != MAP_FAILED);
    for (uint64_t i = 0; i < 0x2000000; i++) cpu[2][i] = (uint8_t)(i * 37 + (i >> 12));
    mtl_pool_add(cpu[2], 0x2000000); nvn_dirty_add_range(cpu[2], 0x2000000);
    *(pool_t *)&physical[2] = (pool_t){MAGIC('P','O','O','L'), 0x124, cpu[2], 0x2000000};
    request large[3] = {{&physical[2], 0, large_offset, 0x400000, 0, 0},
        {&physical[2], 0x800000, large_offset + 0x400000, 0x400000, 0, 0},
        {&physical[2], 0x1000000, large_offset + 0x800000, large_size - 0x800000, 0, 0}};
    assert(h_nvnMemoryPoolMapVirtual(&virtual_pool, 3, (const NVNmappingRequest *)large));
    map(0, 0xd000, large_offset + large_size - 0x1000, 0x1000);
    uint8_t *large_expected = malloc(large_size), *large_actual = malloc(large_size);
    assert(large_expected && large_actual);
    memcpy(large_expected, cpu[2], 0x400000); memcpy(large_expected + 0x400000, cpu[2] + 0x800000, 0x400000);
    memcpy(large_expected + 0x800000, cpu[2] + 0x1000000, large_size - 0x800000);
    memcpy(large_expected + large_size - 0x1000, cpu[0] + 0xd000, 0x1000);
    setenv("DM_VK_VPT_CACHE", "1", 1);
    read_gpu(base + large_offset, large_size, large_actual);
    assert(!memcmp(large_actual, large_expected, large_size));
    map(1, 0xd000, large_offset + large_size - 0x1000, 0x1000);
    memcpy(large_expected + large_size - 0x1000, cpu[1] + 0xd000, 0x1000);
    read_gpu(base + large_offset, large_size, large_actual);
    assert(!memcmp(large_actual, large_expected, large_size));
    map(-1, 0, large_offset + large_size - 0x1000, 0x1000);
    calls = 0;
    assert(nvn_sparse_ranges(base + large_offset, large_size, count_range, NULL) == -1 && calls == 0);
    map(0, 0xd000, large_offset + large_size - 0x1000, 0x1000);
    unsetenv("DM_VK_VPT_CACHE");
    free(large_expected); free(large_actual);
    puts("PASS cached physical runs follow remap and reject a hole before invoking callbacks");
    puts("PASS exact 0x136f000 (19.4336 MiB) synthetic range: every GPU byte checked");
    extern void test_fragment_batch(uint64_t, uint64_t);
    test_fragment_batch(base + large_offset, (uint64_t)(uintptr_t)cpu[2]);
    read_gpu((uint64_t)(uintptr_t)cpu[2], 8, actual);
    assert(*(uint32_t *)actual == 0xabcd3210u);
    assert(!memcmp(actual + 4, cpu[2] + 4, 4));
    read_gpu((uint64_t)(uintptr_t)cpu[2] + 0x800000, 8, actual);
    assert(*(uint32_t *)actual == 0x12345678u);
    puts("PASS fragment batch preserves distinct bytes from both graphics draws");
    test_write_history();

    // An earlier small binding and a later enclosing binding share the same materialized bytes.
    extern uint64_t g_sparse_scatters;
    const uint64_t overlap = base + 0x600000;
    map(0, 0x6000, 0x600000, 0x1000); map(1, 0x6000, 0x601000, 0x1000);
    mtl_sub_begin();
    VkBuffer scatter_buffer; VkDeviceSize scatter_offset;
    assert(vk_buf_at(overlap + 256, 256, &scatter_buffer, &scatter_offset));
    assert(vk_buf_at(overlap, 0x2000, &scatter_buffer, &scatter_offset));
    vkCmdFillBuffer(vk_cmd(), scatter_buffer, scatter_offset, 0x2000, 0x183a5c7eu);
    vk_gpu_wrote(overlap, 0x2000);
    uint64_t scatters = g_sparse_scatters;
    finish();
    assert(g_sparse_scatters - scatters == 2);   // One copy per physical run.
    read_gpu((uint64_t)(uintptr_t)cpu[0] + 0x6000, 0x1000, actual);
    for (unsigned i = 0; i < 0x1000; i += 4) assert(*(uint32_t *)(actual + i) == 0x183a5c7eu);
    read_gpu((uint64_t)(uintptr_t)cpu[1] + 0x6000, 0x1000, actual);
    for (unsigned i = 0; i < 0x1000; i += 4) assert(*(uint32_t *)(actual + i) == 0x183a5c7eu);
    puts("PASS covered scatter writes copy both physical runs once with exact GPU bytes");

    // A physical alias between the small and enclosing writes must retain the final write's order.
    const uint64_t alias_a = base + 0x700000, alias_b = base + 0x710000;
    map(0, 0x7000, 0x700000, 0x1000); map(0, 0x7000, 0x710000, 0x1000);
    mtl_sub_begin();
    assert(vk_buf_at(alias_a + 256, 256, &scatter_buffer, &scatter_offset));
    assert(vk_buf_at(alias_b, 0x1000, &scatter_buffer, &scatter_offset));
    vkCmdFillBuffer(vk_cmd(), scatter_buffer, scatter_offset, 0x1000, 0x11223344u);
    assert(vk_buf_at(alias_a, 0x1000, &scatter_buffer, &scatter_offset));
    vkCmdFillBuffer(vk_cmd(), scatter_buffer, scatter_offset, 0x1000, 0x55667788u);
    vk_gpu_wrote(alias_a, 0x1000); vk_gpu_wrote(alias_b, 0x1000);
    scatters = g_sparse_scatters;
    finish();
    assert(g_sparse_scatters - scatters == 2);
    read_gpu((uint64_t)(uintptr_t)cpu[0] + 0x7000, 0x1000, actual);
    for (unsigned i = 0; i < 0x1000; i += 4) assert(*(uint32_t *)(actual + i) == 0x55667788u);
    puts("PASS covered scatter preserves last-write order across physical aliases");
    // A second operation reads the same virtual buffer before the batch lands.
    const uint64_t deferred = base + 0x800000;
    map(0, 0x1000, 0x800000, 0x1000);
    map(1, 0x1000, 0x801000, 0x1000);
    map(1, 0x2000, 0x802000, 0x1000);
    void vk_sparse_defer(void);
    mtl_sub_begin();
    VkBuffer batch_buf, other_buf;
    VkDeviceSize batch_off, other_off;
    assert(vk_buf_at(deferred, 0x2000, &batch_buf, &batch_off));
    vkCmdFillBuffer(vk_cmd(), batch_buf, batch_off, 0x1000, 0x239f814du);
    vk_img_barrier_all(vk_cmd());
    vk_gpu_wrote(deferred, 0x1000);
    uint64_t before_batch = g_sparse_scatters;
    vk_sparse_defer();
    assert(vk_buf_at(deferred, 0x2000, &other_buf, &other_off));
    assert(batch_buf == other_buf && batch_off == other_off && g_sparse_scatters == before_batch);
    vkCmdFillBuffer(vk_cmd(), batch_buf, batch_off + 0x1000, 0x1000, 0x12ad72e8u);
    vk_img_barrier_all(vk_cmd());
    vk_gpu_wrote(deferred + 0x1000, 0x1000);
    vk_sparse_defer();
    assert(g_sparse_scatters == before_batch);
    // A new gather must land both previous writes before refreshing the snapshot.
    assert(vk_buf_at(deferred, 0x3000, &other_buf, &other_off));
    assert(g_sparse_scatters == before_batch + 2);
    finish();
    read_gpu(deferred, 0x3000, actual);
    for (unsigned i = 0; i < 0x1000; i += 4) {
        assert(*(uint32_t *)(actual + i) == 0x239f814du);
        assert(*(uint32_t *)(actual + 0x1000 + i) == 0x12ad72e8u);
    }
    assert(!memcmp(actual + 0x2000, cpu[1] + 0x2000, 0x1000));
    puts("PASS deferred scatter combines two GPU writes and lands before a larger gather");
    image_array_read();
    sparse_texture_generation();
    map(0, 0x8000, 0x400000, 0x4000);
    map(1, 0xc000, 0x403000, 0x1000);
    extern void test_sparse_draw(uint64_t, uint8_t *);
    test_sparse_draw(base + 0x400000, cpu[0] + 0x8000);
#ifdef DM_RISE_CULL_TEST
    extern void test_rise_culling(void);
    test_rise_culling();
#endif
    puts("ALL SPARSE BUFFER DEVICE TESTS PASSED");
    return 0;
}
