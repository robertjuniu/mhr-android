// Frame generation (DM_FG, live; included by gfx_vk_present.cumul.c). Monster Hunter Rise renders at 30 fps (perf_android.c holds DM_FG_FPS) and a predicted
// frame goes to the screen between two real ones, extrapolated from the last real frame alone: the real frame is shown as soon as it is done, with no wait
// for the next one (interpolation's ~17-20 ms), so nothing is added to what 30 fps costs. Mob-FGSR's extrapolation (Yang et al., SIGGRAPH 2024;
// github.com/Mob-FGSR/MobFGSR, CC BY-NC 4.0) on the game's own motion vectors and depth (reports/Geração de quadros no Rise.md):
//  1. the replay notes the frame's main colour pass (gfx_vk_exec.c vk_fg_scene): R and G of its RGBA16F slot 1 are the motion vectors, and its depth;
//  2. when the frame's final pass (into the window texture) ends, both are copied in the replay's command buffer into a snapshot buffer (gfx_vk_exec.c fg_snapshot,
//     a ring of FG_SNAP), which the present of that window texture takes (fg_capture);
//  3. the present thread shows the real frame, copying its picture (fg_prepare: g_fg.fin), and runs fg/*.comp (fg_spv.h, fg-shaders.py): the calibration of the
//     vectors (signs and scale, learned against the last real picture: fg_calib_read), the HUD mask, the splat of each texel to where it will be, the fill of
//     the cracks and the backward warp with a Catmull-Rom sample (fg_generate);
//  4. the predicted picture is presented a vsync after the real one (VK_GOOGLE_display_timing), with the overlay as any frame.
// Until the vectors are calibrated (the camera has to move for a moment) no frame is predicted: the real one stays two vsyncs, as at 30 fps.
// DM_FG_MV=<0-7> forces a candidate (bit 0: x negated, bit 1: y negated, bit 2: half scale); DM_FG_ZSTD=1 takes smaller depth as nearer (not reversed Z)
static void present_window(vkimg_t *im, const int crop[4], double period, uint64_t ticket, int generated);
#include "fg_spv.h"
#include "fg_capture.h"
typedef struct { int32_t rs[2], os[2], crop[4]; float mvs[2], delta; uint32_t flags, dofs; float thr, maxpx; uint32_t epoch; float gmv[2]; } fg_pc;   // fg_common.glsl's push constants
_Static_assert(sizeof(fg_pc) == 72, "fg_pc");
static int fg_mode(void) {   // DM_FG (live, read every 30 calls on each thread): 0 off, 1 extrapolation, 2 interpolation (fg_generate)
    static __thread unsigned k; static __thread int m;
    if (!(k++ % 30)) { const char *e = getenv("DM_FG"); int v = e ? atoi(e) : 0; m = v == 1 || v == 2 ? v : 0; }
    int dm_perf_fg_suspended(void);
    return dm_perf_fg_suspended() ? 0 : m;
}
static int fg_on(void) { return fg_mode() > 0; }
static void fg_full_barrier(VkCommandBuffer cb) {   // (its second scope reaches later submissions on the queue too)
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static int fg_fullbar_on(void) {
    static unsigned k; static int on;
    if (!(k++ % 60)) { const char *e = getenv("DM_FG_FULLBAR"); on = e && atoi(e) > 0; }
    return on;
}
static void fg_xfer_barrier(VkCommandBuffer cb) {
    if (fg_fullbar_on()) { fg_full_barrier(cb); return; }
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static void fg_compute_barrier(VkCommandBuffer cb) {
    if (fg_fullbar_on()) { fg_full_barrier(cb); return; }
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static void fg_queue_idle(void) { extern pthread_mutex_t g_vk_queue_mu; pthread_mutex_lock(&g_vk_queue_mu); vkQueueWaitIdle(V.q); pthread_mutex_unlock(&g_vk_queue_mu); }
static VkResult fg_submit(VkCommandBuffer cb, VkFence f) {
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    extern pthread_mutex_t g_vk_queue_mu; pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vkQueueSubmit(V.q, 1, &si, f); pthread_mutex_unlock(&g_vk_queue_mu);
    return r;
}
static int fg_buffer(VkDeviceSize n, VkBufferUsageFlags use, VkMemoryPropertyFlags props, VkBuffer *b, VkDeviceMemory *m) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    *b = VK_NULL_HANDLE; *m = VK_NULL_HANDLE;
    if (vkCreateBuffer(V.dev, &bi, NULL, b)) { *b = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, *b, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, props, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, m)) { *m = VK_NULL_HANDLE; vkDestroyBuffer(V.dev, *b, NULL); *b = VK_NULL_HANDLE; return 0; }
    if (vkBindBufferMemory(V.dev, *b, *m, 0)) { vkFreeMemory(V.dev, *m, NULL); vkDestroyBuffer(V.dev, *b, NULL); *b = VK_NULL_HANDLE; *m = VK_NULL_HANDLE; return 0; }
    return 1;
}
static void fg_buffer_drop(VkBuffer *b, VkDeviceMemory *m) { if (*b) vkDestroyBuffer(V.dev, *b, NULL); if (*m) vkFreeMemory(V.dev, *m, NULL); *b = VK_NULL_HANDLE; *m = VK_NULL_HANDLE; }

// ---- the snapshot, on the replay's thread (present_enqueue) ----
// gfx_vk_exec.c copies the scene's vectors and depth when the frame's final pass (into the window texture) ends, in the replay's own command buffer; the present
// takes the snapshot of the window texture it shows. (APK own11 copied them at the present: the next frame's, whenever the game submitted its scene first.)
static fg_cap_t fg_capture(vkimg_t *im) {
    fg_cap_t r = {.slot = -1};
    if (im && vk_fg_take(im, &r) && !fg_on()) r = (fg_cap_t){.slot = -1};
    return r;
}

// ---- the generation, on the present thread ----
enum { FGP_CALIB, FGP_FILL, FGP_FILL1, FGP_GAP, FGP_GAP1, FGP_MASK, FGP_MVFIX, FGP_SPLAT, FGP_SPLATI, FGP_SPLATI1, FGP_WARP, FGP_WARPH, FGP_WARPHT, FGP_WARPI, FGP_WARPIT, FGP_N };   // (fg_spv.h's order: the files' names sorted)
enum { FG_TQ = 16 };   // timestamps a slot: the start and one after each dispatch
static struct {
    int ready, bad, has_splat1; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe[FGP_N]; VkDescriptorPool dp; VkDescriptorSet set[2]; VkSampler samp;
    VkCommandPool pool; VkCommandBuffer cb[3]; VkFence fence[3]; uint64_t k;   // two command buffers in turn; the third copies the real picture (interpolation)
    VkBuffer calb[2]; VkDeviceMemory calm[2]; uint32_t *calp[2]; int cal_pending[2];   // calibration sums, read once the command buffer is done
    VkImage fin[2]; VkDeviceMemory finm[2]; VkImageView finv[2]; int cur, have_prev, copied;   // the last two real pictures (fin[cur]: the newest after fg_prepare's copy)
    vkimg_t gen[2]; VkDeviceMemory genm[2]; VkImageView genv[2];   // the predicted pictures, presented as any image
    vkimg_t finimg[2]; fg_cap_t pcap; double ui_acc[2], ui_last; int hl_off, hl_bad; float gmv[2]; uint32_t gmv_n;   // the HUD's share of the picture (calibration grid), and the scene without the HUD given up   // interpolation: the real pictures, presented after the one in between; the last real frame's snapshot
    uint32_t ow, oh; VkFormat ofmt;   // the window texture's size and format
    VkBuffer rb; VkDeviceMemory rbm; VkDeviceSize rcap, rstride; VkBuffer mb; VkDeviceMemory mbm;   // splat key, index and filled index (render size); the HUD mask (output size)
    double acc[10], last[9]; int mv, vote, votes;   // calibration: sums (8 candidates, no motion, samples), the last averages, the candidate in use, the vote
    uint64_t frames, made, no_scene, no_prev, no_cal, no_time;
    VkImage copy_to; uint64_t want_at, real_at;   // present_window: the real picture's copy; the predicted frame's desired time; the real frame's
    // the generation's own GPU time (timestamps around cb[0..1]): gpu_ns, the latest, goes into the frame's GPU time (mtl_present) for the dynamic resolution and the T4,
    // which saw only the game's submissions (2026-11-27, own25 hot: x1.000 the whole session, and the T4 suspended the generation: 30 on screen)
    VkQueryPool tq; int tq_on[2]; int64_t gpu_ns; double gpu_sum; uint32_t gpu_n, gpu_seq;   // gpu_seq: timings read so far (mtl_present: a generation ran since the last frame)
    int tq_j; uint8_t tq_n[2], tq_lab[2][FG_TQ]; double st_sum[FGP_N + 1];   // a timestamp after each dispatch (tq_j: the slot being recorded, -1 none); per stage, FGP_N = the HUD's counts
    VkBuffer tiles_ab; int counts_stale;   // the HUD capture whose 8x8 tile bits (bit 0) the last submission left in mb; the per-texel counts skipped while the exact mask ran
    double ui_now; int menu_hold, menu_why; uint64_t no_menu[5]; uint32_t fd_hist[4], over_n;   // menus (fg_menu): the HUD's share in the last frame read, the hold, the counts
    uint32_t epoch, rp_clears; int rp_fresh;   // the 1-pass splat's epoch (fg_splati1.comp: rpack cleared only when new or when the epoch wraps), clears in the last 600 real frames
} g_fg = {.mv = -1, .vote = -1};
static int fg_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags use, VkImage *img, VkDeviceMemory *mem, VkImageView *view) {
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE; *view = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(V.dev, &ic, NULL, img); if (r) { *img = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, *img, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    r = vkAllocateMemory(V.dev, &ai, NULL, mem); if (r) *mem = VK_NULL_HANDLE;
    if (!r) r = vkBindImageMemory(V.dev, *img, *mem, 0);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, *img, VK_IMAGE_VIEW_TYPE_2D, fmt, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (!r) r = vkCreateImageView(V.dev, &vi, NULL, view);
    if (r) { if (*view) vkDestroyImageView(V.dev, *view, NULL); vkDestroyImage(V.dev, *img, NULL); if (*mem) vkFreeMemory(V.dev, *mem, NULL); *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE; *view = VK_NULL_HANDLE; return 0; }
    return 1;
}
int vk_fg_snapshot_color(VkCommandBuffer cb, const vkimg_t *src, vkimg_t *dst) {
    if (src->samples != 1 || !(src->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        (src->fmt != VK_FORMAT_R8G8B8A8_UNORM && src->fmt != VK_FORMAT_B8G8R8A8_UNORM))
        return 0;
    if (!dst->img) {
        VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!fg_image(src->w, src->h, src->fmt, use, &dst->img, &dst->mem, &dst->full)) return 0;
        dst->w = src->w; dst->h = src->h; dst->fmt = src->fmt;
        dst->aspect = VK_IMAGE_ASPECT_COLOR_BIT; dst->d = dst->levels = dst->layers = dst->samples = 1;
        barrier(cb, dst->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        dst->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    if (src->w != dst->w || src->h != dst->h || src->fmt != dst->fmt) return 0;
    VkImageSubresourceLayers layer = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkImageCopy copy = {layer, {0, 0, 0}, layer, {0, 0, 0}, {dst->w, dst->h, 1}};
    vkCmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    return 1;
}
static void fg_image_drop(VkImage *img, VkDeviceMemory *mem, VkImageView *view) {
    if (*view) vkDestroyImageView(V.dev, *view, NULL); if (*img) vkDestroyImage(V.dev, *img, NULL); if (*mem) vkFreeMemory(V.dev, *mem, NULL);
    *view = VK_NULL_HANDLE; *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
}
static void fg_cand(int c, float s[2]);
static int fg_fail(const char *what, VkResult r) { g_fg.bad = 1; VKLOG("[RED] [fg] %s: %d; no frame generation", what, r); return 0; }
static int64_t fg_gpu_ns_recent(void) { return __atomic_load_n(&g_fg.gpu_ns, __ATOMIC_RELAXED); }
static int fg_setup(void) {
    if (g_fg.ready || g_fg.bad) return g_fg.ready;
    static const VkDescriptorType ty[18] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    VkDescriptorSetLayoutBinding b[18]; for (uint32_t i = 0; i < 18; i++) b[i] = (VkDescriptorSetLayoutBinding){i, ty[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 18, b};
    VkResult r = vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_fg.dsl); if (r) return fg_fail("descriptor set layout", r);
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fg_pc)};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_fg.dsl, 1, &pr};
    if ((r = vkCreatePipelineLayout(V.dev, &pli, NULL, &g_fg.pl))) return fg_fail("pipeline layout", r);
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 26}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 2, 3, ps};
    if ((r = vkCreateDescriptorPool(V.dev, &dpi, NULL, &g_fg.dp))) return fg_fail("descriptor pool", r);
    VkDescriptorSetLayout two[2] = {g_fg.dsl, g_fg.dsl}; VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fg.dp, 2, two};
    if ((r = vkAllocateDescriptorSets(V.dev, &dai, g_fg.set))) return fg_fail("descriptor sets", r);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if ((r = vkCreateSampler(V.dev, &si, NULL, &g_fg.samp))) return fg_fail("sampler", r);
    static const struct { const uint32_t *w; size_t n; int opt; } spv[FGP_N] = {
        {fg_calib_spv, sizeof fg_calib_spv, 0}, {fg_fill_spv, sizeof fg_fill_spv, 0}, {fg_fill1_spv, sizeof fg_fill1_spv, 1}, {fg_gap_spv, sizeof fg_gap_spv, 0},
        {fg_gap1_spv, sizeof fg_gap1_spv, 1}, {fg_mask_spv, sizeof fg_mask_spv, 0}, {fg_mvfix_spv, sizeof fg_mvfix_spv, 0}, {fg_splat_spv, sizeof fg_splat_spv, 0}, {fg_splati_spv, sizeof fg_splati_spv, 0},
        {fg_splati1_spv, sizeof fg_splati1_spv, 1}, {fg_warp_spv, sizeof fg_warp_spv, 0}, {fg_warph_spv, sizeof fg_warph_spv, 0},
        {fg_warpht_spv, sizeof fg_warpht_spv, 0}, {fg_warpi_spv, sizeof fg_warpi_spv, 0}, {fg_warpit_spv, sizeof fg_warpit_spv, 0}};
    for (int i = 0; i < FGP_N; i++) {
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, spv[i].n, spv[i].w}; VkShaderModule m;
        r = vkCreateShaderModule(V.dev, &mi, NULL, &m);
        if (r) { if (spv[i].opt) { g_fg.pipe[i] = VK_NULL_HANDLE; continue; } return fg_fail("shader module", r); }
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL}, g_fg.pl, VK_NULL_HANDLE, -1};
        r = vkCreateComputePipelines(V.dev, V.pcache, 1, &ci, NULL, &g_fg.pipe[i]); vkDestroyShaderModule(V.dev, m, NULL);
        if (r) { if (spv[i].opt) { g_fg.pipe[i] = VK_NULL_HANDLE; continue; } return fg_fail("compute pipeline", r); }
    }
    g_fg.has_splat1 = g_fg.pipe[FGP_SPLATI1] != VK_NULL_HANDLE && g_fg.pipe[FGP_FILL1] != VK_NULL_HANDLE && g_fg.pipe[FGP_GAP1] != VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
    if ((r = vkCreateCommandPool(V.dev, &pci, NULL, &g_fg.pool))) return fg_fail("command pool", r);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_fg.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 3};
    if ((r = vkAllocateCommandBuffers(V.dev, &ai, g_fg.cb))) return fg_fail("command buffers", r);
    { VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT}; if ((r = vkCreateFence(V.dev, &f, NULL, &g_fg.fence[2]))) return fg_fail("fence", r); }
    g_fg.pcap.slot = -1;
    if (V.props.limits.timestampComputeAndGraphics) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * FG_TQ}; g_fg.tq_j = -1; if (vkCreateQueryPool(V.dev, &qi, NULL, &g_fg.tq)) g_fg.tq = VK_NULL_HANDLE; }
    for (int i = 0; i < 2; i++) {
        VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        if ((r = vkCreateFence(V.dev, &f, NULL, &g_fg.fence[i]))) return fg_fail("fence", r);
        if (!fg_buffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &g_fg.calb[i], &g_fg.calm[i]))
            return fg_fail("calibration buffer", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        void *p; if ((r = vkMapMemory(V.dev, g_fg.calm[i], 0, VK_WHOLE_SIZE, 0, &p))) return fg_fail("calibration buffer map", r);
        g_fg.calp[i] = p;
    }
    { char path[1024]; const char *root = getenv("DM_ROOT"); snprintf(path, sizeof path, "%s/fg-mv.txt", root ? root : "."); FILE *f = fopen(path, "r"); int v = -1;   // the last session's calibration
      if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
      if (v >= 0 && v < 8) { g_fg.mv = g_fg.vote = v; g_fg.votes = 2; } }
    g_fg.ready = 1;
    if (g_fg.mv >= 0) { float s[2]; fg_cand(g_fg.mv, s); VKLOG("[fg] frame generation ready (motion vectors: candidate %d (x %+g, y %+g) from the last session, checked again as the camera moves)", g_fg.mv, s[0], s[1]); }
    else VKLOG("[fg] frame generation ready (the motion vectors are calibrated once the camera moves)");
    return 1;
}
static int fg_once(void (*rec)(VkCommandBuffer, void *), void *arg) {   // a one-off command buffer, waited for (only when the pictures are made again)
    vkWaitForFences(V.dev, 1, &g_fg.fence[0], VK_TRUE, UINT64_MAX); vkResetFences(V.dev, 1, &g_fg.fence[0]);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(g_fg.cb[0], &bi); rec(g_fg.cb[0], arg); fg_full_barrier(g_fg.cb[0]);
    VkResult r = vkEndCommandBuffer(g_fg.cb[0]); if (!r) r = fg_submit(g_fg.cb[0], g_fg.fence[0]);
    if (r) return fg_fail("set-up submission", r);
    vkWaitForFences(V.dev, 1, &g_fg.fence[0], VK_TRUE, UINT64_MAX); g_fg.cal_pending[0] = 0;
    return 1;
}
static void fg_rec_general(VkCommandBuffer cb, void *arg) {   // every picture from UNDEFINED to GENERAL
    (void)arg; VkImage im[4] = {g_fg.fin[0], g_fg.fin[1], g_fg.gen[0].img, g_fg.gen[1].img};
    for (int i = 0; i < 4; i++) barrier(cb, im[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdFillBuffer(cb, g_fg.mb, 0, VK_WHOLE_SIZE, 0);   // the HUD mask's counts (fg_mask.comp)
}
static int fg_pictures(uint32_t w, uint32_t h, VkFormat fmt) {   // the pictures at the window texture's size and format
    if (g_fg.ow == w && g_fg.oh == h && g_fg.ofmt == fmt) return 1;
    if (g_fg.ow) fg_queue_idle();
    for (int i = 0; i < 2; i++) { fg_image_drop(&g_fg.fin[i], &g_fg.finm[i], &g_fg.finv[i]); fg_image_drop(&g_fg.gen[i].img, &g_fg.genm[i], &g_fg.genv[i]); }
    fg_buffer_drop(&g_fg.mb, &g_fg.mbm); g_fg.ow = g_fg.oh = 0; g_fg.have_prev = 0; g_fg.tiles_ab = VK_NULL_HANDLE;
    int ok = 1;
    for (int i = 0; i < 2 && ok; i++) {
        ok = fg_image(w, h, fmt, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &g_fg.fin[i], &g_fg.finm[i], &g_fg.finv[i])
          && fg_image(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &g_fg.gen[i].img, &g_fg.genm[i], &g_fg.genv[i]);
        vkimg_t *g = &g_fg.gen[i]; g->fmt = VK_FORMAT_R8G8B8A8_UNORM; g->w = w; g->h = h; g->d = g->layers = g->levels = g->samples = 1; g->vtype = VK_IMAGE_VIEW_TYPE_2D;
        g->aspect = VK_IMAGE_ASPECT_COLOR_BIT; g->layout = VK_IMAGE_LAYOUT_GENERAL;
        vkimg_t *r = &g_fg.finimg[i]; *r = *g; r->img = g_fg.fin[i]; r->fmt = fmt;
    }
    // The temporal HUD mask and one coverage word per 8x8 tile.
    // Then the panels pass's indirect dispatch (4 words) and its list of tiles (fg_common.glsl ui_args)
    VkDeviceSize tiles = (VkDeviceSize)((w+7)/8) * ((h+7)/8), mask_size = ((VkDeviceSize)w * h + 2 * tiles + 4) * 4;
    if (ok) ok = fg_buffer(mask_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_fg.mb, &g_fg.mbm);
    if (!ok) return fg_fail("pictures", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    if (!fg_once(fg_rec_general, NULL)) return 0;
    g_fg.ow = w; g_fg.oh = h; g_fg.ofmt = fmt; VKLOG("[fg] pictures %ux%u format %d", w, h, fmt);
    return 1;
}
static int fg_render_bufs(uint32_t w, uint32_t h) {   // the splat's buffers at the render size: key, index, filled index, chosen motion, 64-bit packed splat, and cached (o0,d1) (8 ranges of one buffer)
    VkDeviceSize a = V.props.limits.minStorageBufferOffsetAlignment > 256 ? V.props.limits.minStorageBufferOffsetAlignment : 256;
    VkDeviceSize stride = ((VkDeviceSize)w * h * 4 + a - 1) / a * a;
    // A smaller scene reuses the buffer with a new stride: the 1-pass splat's region then holds other ranges' old words, whose top bits beat any epoch (the
    // whole picture flickering and warped from the dynamic resolution's step to x0.8 on, own41-own50, 2026-12-02): cleared again whenever the stride changes
    if (8 * stride <= g_fg.rcap) { if (stride != g_fg.rstride) g_fg.rp_fresh = 1; g_fg.rstride = stride; return 1; }
    if (g_fg.rb) { fg_queue_idle(); fg_buffer_drop(&g_fg.rb, &g_fg.rbm); g_fg.rcap = 0; }
    if (!fg_buffer(8 * stride, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_fg.rb, &g_fg.rbm))
        return fg_fail("splat buffers", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    g_fg.rcap = 8 * stride; g_fg.rstride = stride; g_fg.rp_fresh = 1; VKLOG("[fg] splat buffers for %ux%u (%.1f MB, 1-pass %s)", w, h, g_fg.rcap / 1048576.0, g_fg.has_splat1 ? "on" : "off");
    return 1;
}
static int fg_prepare(const vkimg_t *im, int mode) {   // before the real frame's present: 1 = frame generation for it (mode 1: present_window copies its picture to g_fg.fin[g_fg.cur]; 2: fg_copy_now)
    g_fg.copied = 0;
    if (!mode) { g_fg.have_prev = 0; g_fg.pcap.slot = -1; g_fg.real_at = 0; return 0; }
    if (im->fmt != VK_FORMAT_R8G8B8A8_UNORM && im->fmt != VK_FORMAT_B8G8R8A8_UNORM) { VKRED_ONCE(132, "[fg] window texture format %d: no frame generation", im->fmt); return 0; }
    if (!V.has_dtiming) { VKRED_ONCE(133, "[fg] no VK_GOOGLE_display_timing: no frame generation"); return 0; }
    if (!fg_setup() || !fg_pictures(im->w, im->h, im->fmt)) return 0;
    g_fg.copy_to = mode == 1 ? g_fg.fin[g_fg.cur] : VK_NULL_HANDLE; return 1;
}
static void fg_copy_now(const vkimg_t *im) {   // interpolation: the real picture into g_fg.fin[g_fg.cur], before the game may draw into the window texture again (g_pq_done)
    vkWaitForFences(V.dev, 1, &g_fg.fence[2], VK_TRUE, UINT64_MAX); vkResetFences(V.dev, 1, &g_fg.fence[2]);
    VkCommandBuffer cb = g_fg.cb[2]; VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi); fg_full_barrier(cb);
    VkImageCopy c = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {im->w, im->h, 1}};
    vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_fg.fin[g_fg.cur], VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    fg_full_barrier(cb);
    VkResult r = vkEndCommandBuffer(cb); if (!r) r = fg_submit(cb, g_fg.fence[2]);
    if (r) { VKRED_ONCE(136, "[fg] picture copy: %d", r); VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT}; vkDestroyFence(V.dev, g_fg.fence[2], NULL); vkCreateFence(V.dev, &f, NULL, &g_fg.fence[2]); return; }
    g_fg.copied = 1;
}
static void fg_copy_picture(VkCommandBuffer cb, const vkimg_t *im) {   // present_window, after the real frame's blit
    VkImageCopy c = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {im->w, im->h, 1}};
    vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_fg.copy_to, VK_IMAGE_LAYOUT_GENERAL, 1, &c); g_fg.copied = 1;
}
static void fg_cand(int c, float s[2]) { float k = c & 4 ? 0.5f : 1.0f; s[0] = c & 1 ? -k : k; s[1] = c & 2 ? -k : k; }
static void fg_calib_read(int j) {   // the sums of a finished command buffer: per 20,000 samples a vote for the candidate that explains the motion; two in a row choose it
    const uint32_t *p = g_fg.calp[j];
    if (p[11]) {   // with the scene without the HUD: the share of the picture its HUD drew on, this frame (fg_menu) and per 30 real frames
        g_fg.ui_now = (double)p[10] / p[11]; g_fg.ui_acc[0] += p[10]; g_fg.ui_acc[1] += p[11];
        if (g_fg.ui_acc[1] >= 30 * 9216) {
            g_fg.ui_last = g_fg.ui_acc[0] / g_fg.ui_acc[1]; g_fg.ui_acc[0] = g_fg.ui_acc[1] = 0;
            g_fg.hl_bad = g_fg.ui_last > 0.4 ? g_fg.hl_bad + 1 : 0;
            // (never given up: the fade into the village draws over the whole picture in the HUD's pass, 87-100% for a moment, and giving up then turned the
            //  exact mask off for the whole session, APK own19-own20; a picture all HUD only keeps the real frame there)
        }
    }
    if (p[14] >= 32) { g_fg.gmv[0] = (float)(int32_t)p[12] / 65536.0f / p[14]; g_fg.gmv[1] = (float)(int32_t)p[13] / 65536.0f / p[14]; } else g_fg.gmv[0] = g_fg.gmv[1] = 0;
    g_fg.gmv_n = p[14];
    if (g_fg.cal_pending[j] == 2) return;   // HUD share + camera gmv only
    if (!p[9]) return;
    for (int c = 0; c < 9; c++) g_fg.acc[c] += p[c] / 4096.0;
    g_fg.acc[9] += p[9];
    if (g_fg.acc[9] < 20000) return;
    double a[9]; for (int c = 0; c < 9; c++) a[c] = g_fg.acc[c] / g_fg.acc[9];
    memcpy(g_fg.last, a, sizeof a); memset(g_fg.acc, 0, sizeof g_fg.acc);
    int b = 0; for (int c = 1; c < 8; c++) if (a[c] < a[b]) b = c;
    int b2 = b ? 0 : 1; for (int c = 0; c < 8; c++) if (c != b && a[c] < a[b2]) b2 = c;
    int vote = a[b] < 0.85 * a[8] && a[b] < 0.95 * a[b2] ? b : -1;
    if (vote == g_fg.vote) g_fg.votes++; else { g_fg.vote = vote; g_fg.votes = 1; }
    if (vote >= 0 && g_fg.votes >= 2 && vote != g_fg.mv) {
        float s[2]; fg_cand(vote, s); g_fg.mv = vote;
        { char path[1024]; const char *root = getenv("DM_ROOT"); snprintf(path, sizeof path, "%s/fg-mv.txt", root ? root : "."); FILE *f = fopen(path, "w"); if (f) { fprintf(f, "%d\n", vote); fclose(f); } }   // (kept for the next session)
        VKLOG("[fg] motion vectors: candidate %d (x %+g, y %+g): error %.4f, with no motion %.4f, runner-up %d %.4f", vote, s[0], s[1], a[b], a[8], b2, a[b2]);
    }
}
static int fg_mv(void) {   // the candidate in use: DM_FG_MV (live), else the calibrated one (-1: none yet)
    static unsigned k; static int force = -1;
    if (!(k++ % 30)) { const char *e = getenv("DM_FG_MV"); force = e && *e && atoi(e) >= 0 && atoi(e) < 8 ? atoi(e) : -1; }
    return force >= 0 ? force : g_fg.mv;
}
static VkDeviceSize fg_args_at(void) { return ((VkDeviceSize)g_fg.ow * g_fg.oh + (VkDeviceSize)((g_fg.ow + 7) / 8) * ((g_fg.oh + 7) / 8)) * 4; }   // (fg_common.glsl ui_args)
static void fg_dispatch_ex(VkCommandBuffer cb, int pipe, const fg_pc *pc, uint32_t x, uint32_t y, int indirect, int bar) {   // indirect: the groups from mb's args (fg_mask.comp)
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg.pipe[pipe]);
    vkCmdPushConstants(cb, g_fg.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *pc, pc);
    if (indirect) vkCmdDispatchIndirect(cb, g_fg.mb, fg_args_at()); else vkCmdDispatch(cb, (x + 7) / 8, (y + 7) / 8, 1);
    if (bar) fg_compute_barrier(cb);
    int j = g_fg.tq_j;
    if (j >= 0 && g_fg.tq_n[j] + 1 < FG_TQ) { int n = ++g_fg.tq_n[j]; g_fg.tq_lab[j][n] = (uint8_t)(pipe == FGP_MASK && (pc->flags & 64u) ? FGP_N : pipe);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_fg.tq, (uint32_t)(FG_TQ * j + n)); }
}
static void fg_dispatch_ind(VkCommandBuffer cb, int pipe, const fg_pc *pc, uint32_t x, uint32_t y, int indirect) { fg_dispatch_ex(cb, pipe, pc, x, y, indirect, 1); }
static void fg_dispatch(VkCommandBuffer cb, int pipe, const fg_pc *pc, uint32_t x, uint32_t y) { fg_dispatch_ex(cb, pipe, pc, x, y, 0, 1); }
static void fg_dispatch_nb(VkCommandBuffer cb, int pipe, const fg_pc *pc, uint32_t x, uint32_t y) { fg_dispatch_ex(cb, pipe, pc, x, y, 0, 0); }
// DM_FG_SHOT=<n> (live): the next n predicted frames are written to DM_ROOT as PPM files, with the real frame they come from and the one before:
// fg_<n>_prev.ppm, fg_<n>_real.ppm, fg_<n>_pred.ppm, and fg_<n>_mask.ppm (red: kept as HUD; green: a gap nothing landed on; blue: the real frame's luminance).
// The present thread waits for each (a stall of a frame or two): for looking at what the generation does, not for playing
// DM_FG_ORIGIN=1 adds the HDR mask and sample choices from that same interpolated image.
enum { FG_TRACE_ORIGIN = 2048u };
static struct {
    VkBuffer buf; VkDeviceMemory mem; uint8_t *p; VkDeviceSize size, origin_off, origin_size;
    int left, trace; uint64_t n;
} g_fgshot;
static int fg_shot_prepare(fg_cap_t c, int mode) {
    static unsigned k;
    if (!(k++ % 30)) {
        const char *e = getenv("DM_FG_SHOT");
        if (e && atoi(e) > 0) {
            g_fgshot.left = atoi(e);
            const char *trace = getenv("DM_FG_ORIGIN");
            g_fgshot.trace = trace && atoi(trace) && mode == 2;
            if (g_fgshot.trace && g_fgshot.left > 4) g_fgshot.left = 4;
            setenv("DM_FG_SHOT", "0", 1);
            VKLOG("[fg] shots: the next %d predicted frames, pixel origin %s", g_fgshot.left, g_fgshot.trace ? "on" : "off");
        }
    }
    if (g_fgshot.left <= 0) return 0;
    VkDeviceSize pic = (VkDeviceSize)g_fg.ow * g_fg.oh * 4, need = 4 * pic + (VkDeviceSize)c.w * c.h * 16;
    g_fgshot.origin_size = 0;
    if (g_fgshot.trace && mode == 2) {
        VkDeviceSize align = V.props.limits.minStorageBufferOffsetAlignment;
        VkDeviceSize origin_size = 4 * pic;
        if (origin_size <= V.props.limits.maxStorageBufferRange) {
            g_fgshot.origin_off = ((need + align - 1) / align) * align;
            g_fgshot.origin_size = origin_size;
            need = g_fgshot.origin_off + origin_size;
        } else VKLOG("[fg] shot origin exceeds storage buffer limit");
    }
    if (need > g_fgshot.size) {
        if (g_fgshot.buf) {
            fg_queue_idle();
            fg_buffer_drop(&g_fgshot.buf, &g_fgshot.mem);
            g_fgshot.size = 0;
        }
        if (!fg_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &g_fgshot.buf, &g_fgshot.mem)) { g_fgshot.left = 0; VKRED_ONCE(135, "[fg] shot buffer"); return 0; }
        void *m;
        if (vkMapMemory(V.dev, g_fgshot.mem, 0, VK_WHOLE_SIZE, 0, &m)) {
            fg_buffer_drop(&g_fgshot.buf, &g_fgshot.mem);
            g_fgshot.left = 0;
            return 0;
        }
        g_fgshot.p = m; g_fgshot.size = need;
    }
    return 1;
}
static void fg_shot_record(VkCommandBuffer cb, fg_cap_t c, VkImage prev, VkImage real, uint32_t flags) {
    VkDeviceSize pic = (VkDeviceSize)g_fg.ow * g_fg.oh * 4;
    VkBufferImageCopy ic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {g_fg.ow, g_fg.oh, 1}};
    ic.bufferOffset = 0; vkCmdCopyImageToBuffer(cb, prev, VK_IMAGE_LAYOUT_GENERAL, g_fgshot.buf, 1, &ic);
    ic.bufferOffset = pic; vkCmdCopyImageToBuffer(cb, real, VK_IMAGE_LAYOUT_GENERAL, g_fgshot.buf, 1, &ic);
    ic.bufferOffset = 2 * pic; vkCmdCopyImageToBuffer(cb, g_fg.gen[0].img, VK_IMAGE_LAYOUT_GENERAL, g_fgshot.buf, 1, &ic);
    VkDeviceSize rn = (VkDeviceSize)c.w * c.h;
    VkBufferCopy bc[4] = {{0, 3 * pic, pic}, {2 * g_fg.rstride, 4 * pic, rn * 4}, {3 * g_fg.rstride, 4 * pic + rn * 4, rn * 4}, {0, 4 * pic + rn * 8, rn * 8}};
    vkCmdCopyBuffer(cb, g_fg.mb, g_fgshot.buf, 1, &bc[0]); vkCmdCopyBuffer(cb, g_fg.rb, g_fgshot.buf, flags & 512u ? 2 : 1, &bc[1]); vkCmdCopyBuffer(cb, c.buf, g_fgshot.buf, 1, &bc[3]);
    VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
}
static void fg_half2(uint32_t w, float f[2]) {   // unpackHalf2x16
    for (int k = 0; k < 2; k++) { uint16_t h = (uint16_t)(w >> (16 * k)); uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, u;
        if (!e) { if (!m) u = s; else { e = 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; u = s | ((e + 112) << 23) | (m << 13); } } else if (e == 31) u = s | 0x7f800000 | (m << 13); else u = s | ((e + 112) << 23) | (m << 13);
        memcpy(&f[k], &u, 4); }
}
static void fg_shot_write(int j, fg_cap_t c, const fg_pc *pc, uint64_t ticket) {
    if (vkWaitForFences(V.dev, 1, &g_fg.fence[j], VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
        g_fgshot.left = 0;
        return;
    }
    const char *root = getenv("DM_ROOT"); uint32_t w = g_fg.ow, h = g_fg.oh; VkDeviceSize pic = (VkDeviceSize)w * h * 4;
    int bgr = g_fg.ofmt == VK_FORMAT_B8G8R8A8_UNORM; uint64_t n = ++g_fgshot.n;
    static const char *nm[4] = {"prev", "real", "pred", "mask"};
    uint8_t *row = malloc((size_t)w * 3); if (!row) return;
    for (int f = 0; f < 4; f++) {
        char path[1100]; snprintf(path, sizeof path, "%s/fg_%03llu_%s.ppm", root ? root : ".", (unsigned long long)n, nm[f]);
        FILE *o = fopen(path, "wb"); if (!o) continue; fprintf(o, "P6\n%u %u\n255\n", w, h);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                if (f < 3) { const uint8_t *s = g_fgshot.p + f * pic + ((size_t)y * w + x) * 4; int sw = f < 2 && bgr; row[3 * x] = s[sw ? 2 : 0]; row[3 * x + 1] = s[1]; row[3 * x + 2] = s[sw ? 0 : 2]; continue; }
                const uint32_t *hud = (const uint32_t *)(g_fgshot.p + 3 * pic), *fil = (const uint32_t *)(g_fgshot.p + 4 * pic);
                const uint8_t *s = g_fgshot.p + pic + ((size_t)y * w + x) * 4;
                int rx = (int)(((x - pc->crop[0]) + 0.5) / pc->crop[2] * c.w), ry = (int)(((y - pc->crop[1]) + 0.5) / pc->crop[3] * c.h);
                int in = x >= (uint32_t)pc->crop[0] && y >= (uint32_t)pc->crop[1] && rx >= 0 && ry >= 0 && rx < (int)c.w && ry < (int)c.h;
                { uint32_t hw = hud[(size_t)y * w + x]; row[3 * x] = (pc->flags & 128u) ? ((hw & 0xc000u) == 0xc000u ? 255 : (hw & 0xc000u) == 0x8000u ? 96 : 0) : hw & 1 ? 255 : 0; }   // (with the exact mask, fg_mask.comp's class: drawn 255, translucent panel 96)
                { uint32_t fw = in ? fil[(size_t)ry * c.w + rx] : 0; row[3 * x + 1] = in && (fw == 0xffffffffu || (fw & 0x8000u)) ? 255 : 0; }   // a gap (0x8000: fg_gap.comp's GAP_BG)
                row[3 * x + 2] = (uint8_t)((s[0] * 77 + s[1] * 150 + s[2] * 29) >> 9);
            }
            fwrite(row, 1, (size_t)w * 3, o);
        }
        fclose(o);
    }
    free(row);
    {   // fg_<n>_mv.ppm, render size: red and green the chosen motion (128 = none, 1 level = 1 output texel), blue where it is not the game's vector
        char path[1100]; snprintf(path, sizeof path, "%s/fg_%03llu_mv.ppm", root ? root : ".", (unsigned long long)n); FILE *o = fopen(path, "wb");
        const uint32_t *mf = (const uint32_t *)(g_fgshot.p + 4 * pic + (VkDeviceSize)c.w * c.h * 4), *cv = (const uint32_t *)(g_fgshot.p + 4 * pic + (VkDeviceSize)c.w * c.h * 8);
        uint8_t *r2 = o ? malloc((size_t)c.w * 3) : NULL;
        if (o && r2) { fprintf(o, "P6\n%u %u\n255\n", c.w, c.h);
            for (uint32_t y = 0; y < c.h; y++) { for (uint32_t x = 0; x < c.w; x++) { size_t i = (size_t)y * c.w + x; float f[2], g[2]; fg_half2(cv[2 * i], g);
                g[0] *= pc->mvs[0]; g[1] *= pc->mvs[1];
                if (pc->flags & 512u) fg_half2(mf[i], f);
                else {
                    float px = g[0] * pc->crop[2], py = g[1] * pc->crop[3];
                    int clip = px * px + py * py > pc->maxpx * pc->maxpx;
                    f[0] = clip ? 0 : g[0]; f[1] = clip ? 0 : g[1];
                }
                for (int k = 0; k < 2; k++) { float v = 128 + f[k] * (k ? pc->crop[3] : pc->crop[2]); r2[3 * x + k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
                r2[3 * x + 2] = (pc->flags & 512u) && (fabsf(f[0] - g[0]) * pc->crop[2] > 0.5f || fabsf(f[1] - g[1]) * pc->crop[3] > 0.5f) ? 255 : 0; }
                fwrite(r2, 1, (size_t)c.w * 3, o); } }
        if (o) fclose(o); free(r2);
    }
    if (pc->flags & FG_TRACE_ORIGIN) {
        char path[1100];
        snprintf(path, sizeof path, "%s/fg_%03llu_origin.bin", root ? root : ".", (unsigned long long)n);
        FILE *o = fopen(path, "wb");
        if (o) {
            int header = fprintf(o, "FGORIGIN1 %u %u %u %u %d %d %d %d %llu %.9g\n",
                                 w, h, c.w, c.h, pc->crop[0], pc->crop[1], pc->crop[2], pc->crop[3], (unsigned long long)ticket, pc->delta);
            size_t len = (size_t)g_fgshot.origin_size;
            size_t written = header > 0 ? fwrite(g_fgshot.p + g_fgshot.origin_off, 1, len, o) : 0;
            if (fclose(o) || written != len) VKLOG("[fg] shot %llu: incomplete pixel origin", (unsigned long long)n);
        } else VKLOG("[fg] shot %llu: could not open pixel origin", (unsigned long long)n);
    }
    VKLOG("[fg] shot %llu written: fg_%03llu_{prev,real,pred,mask}.ppm (ticket %llu, delta %.3f, paired color %d)", (unsigned long long)n, (unsigned long long)n, (unsigned long long)ticket, pc->delta, c.color != NULL);
    g_fgshot.left--;
    if (g_fgshot.trace && g_fgshot.left == 0) {
        fg_buffer_drop(&g_fgshot.buf, &g_fgshot.mem);
        g_fgshot.size = 0;
        g_fgshot.p = NULL;
    }
}
// Menus and full-screen UI (DM_FG=2): the frame in between is made only from a picture whose scene and HUD are told apart, and a menu breaks that: the quest
// board's panels came out warped and doubled (2026-12-02, the user). A real frame gets no frame in between, and the screen shows the real ones (the game's 30)
// while any of these holds, and for DM_FG_MENU_HOLD real frames after (10: 1/3 s; the HUD's share is read two frames late):
//   1 no exact HUD: the HDR picture before and after the HUD's pass was not taken for this frame or the last (the mask by guesswork broke the HUD, own11-own19)
//   2 drawn over: a pass drew into the window texture after the final one, or the final pass had more than DM_FG_MENU_DRAWS draws (1: the tone map alone,
//     pass dump of 2026-11-27): something drawn over the final picture, which the scene's vectors would move
//   3 HUD share: the HUD's passes drew on more than DM_FG_MENU_SHARE of the picture (0.30 since own52: a screen mostly menu; a hunt's HUD alone is 7.5%+
//     and 0.08 paused 338 of 600 real frames in combat; the menus' translucent panels are kept from the real frame with DM_FG_HUDDIM=0. Before, 0.08: the village's HUD 4-6%; the quest counter's menu ~10% once open, 66-100%
//     opening; 0.15 let it through, its panels warped by the quest girl's motion, 2026-12-02, own49; the title 13.6%, a fade 87-100%)
// DM_FG_MENU=0 (live): generate through them, as through own48
static int fg_menu(fg_cap_t c, fg_cap_t pc0, int mode) {
    static unsigned mk; static int on = 1, draws = 1, hold = 10; static double share = 0.55;
    if (!(mk++ % 30)) { const char *e = getenv("DM_FG_MENU"); on = !(e && *e && !atoi(e));
        e = getenv("DM_FG_MENU_DRAWS"); draws = e && *e ? atoi(e) : 1; e = getenv("DM_FG_MENU_SHARE"); share = e && *e ? atof(e) : 0.55;
        e = getenv("DM_FG_MENU_HOLD"); hold = e && *e ? atoi(e) : 10; if (hold < 0) hold = 0; }
    g_fg.fd_hist[c.fdraws <= 1 ? 0 : c.fdraws == 2 ? 1 : c.fdraws < 10 ? 2 : 3]++; if (c.over) g_fg.over_n++;
    int hl = c.ab && (mode == 1 || (pc0.slot >= 0 && pc0.ab)) && !g_fg.hl_off;
    int why = !on ? 0 : mode == 2 && !hl ? 1 : draws > 0 && (c.over || (int)c.fdraws > draws) ? 2 : share > 0 && hl && g_fg.ui_now > share ? 3 : 0;   // (DM_FG_MENU_DRAWS=0, DM_FG_MENU_SHARE=0: that sign off)
    if (why) { g_fg.menu_hold = hold; g_fg.menu_why = why; }
    else if (on && g_fg.menu_hold > 0) { g_fg.menu_hold--; why = 4; }
    static int was; static uint64_t said_at; int now = why != 0;
    if (now != was && g_fg.frames - said_at >= 30) {   // (a transition a second at most in the log)
        static const char *const W[5] = {"", "no exact HUD", "drawn over after the final pass", "the HUD's share", "held"};
        VKLOG("[fg] %s (%s; final pass draws %u, passes after it %u, HUD share %.1f%%)", now ? "menu or full-screen UI: no frame in between" : "frames in between again",
              W[now ? g_fg.menu_why : 0], c.fdraws, c.over, 100 * g_fg.ui_now);
        said_at = g_fg.frames; was = now;
    }
    return why;
}
static void fg_generate(fg_cap_t c, const int crop[4], double period, int mode, uint64_t ticket, int drop) {   // drop (present_drain): 1 nothing shown, 2 no frame in between   // after the real frame's g_pq_done. Mode 1: the real frame is on screen; predicts and presents
    // the frames up to the next real one. Mode 2: the real frame is copied, not shown; makes the frame between the last real one and this one, presents it, then this one
    // (from its copy) an output frame later: the real frame waits one output frame (16.7 ms at 60), and the picture in between knows what each real frame shows
    g_fg.frames++;
    int j = (int)(g_fg.k++ & 1);
    { uint64_t w0 = mono_ns(); vkWaitForFences(V.dev, 1, &g_fg.fence[j], VK_TRUE, UINT64_MAX); g_pt_fgw += mono_ns() - w0; }
    if (g_fg.cal_pending[j]) { fg_calib_read(j); g_fg.cal_pending[j] = 0; }
    if (g_fg.tq_on[j]) { uint64_t t[FG_TQ]; uint32_t n = g_fg.tq_n[j]; g_fg.tq_on[j] = 0; double tp = V.props.limits.timestampPeriod;
        if (n && vkGetQueryPoolResults(V.dev, g_fg.tq, FG_TQ * (uint32_t)j, n + 1, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[n] > t[0]) {
            int64_t ns = (int64_t)((double)(t[n] - t[0]) * tp);
            for (uint32_t i = 1; i <= n; i++) if (t[i] >= t[i - 1]) g_fg.st_sum[g_fg.tq_lab[j][i]] += (double)(t[i] - t[i - 1]) * tp;
            __atomic_store_n(&g_fg.gpu_ns, ns, __ATOMIC_RELAXED); __atomic_fetch_add(&g_fg.gpu_seq, 1, __ATOMIC_RELEASE); g_fg.gpu_sum += (double)ns; g_fg.gpu_n++; } }
    VkBuffer tiles_ab = g_fg.tiles_ab, tiles_set = VK_NULL_HANDLE; g_fg.tiles_ab = VK_NULL_HANDLE;   // (valid only from the submission right before)
    int cur = g_fg.cur, prev_ok = g_fg.have_prev && g_fg.copied;
    if (g_fg.copied) { g_fg.cur ^= 1; g_fg.have_prev = 1; } else g_fg.have_prev = 0;   // this picture is the last one from now on
    // The predicted frames go out at the output rate (DM_FG_OUT, live: 60 fps), in whole vsyncs of the panel, evenly between two real frames. Spaced by the panel's
    // vsync (APK own11), a 120 Hz panel got two at +8.3 and +16.7 ms and then nothing until the next real one: the counter at 90, the motion at 1/4, 1/2, still,
    // then the jump, and 2 of 3 frames shown a vsync or two late (2026-11-27)
    static unsigned ok_; static double out_fps = 60; if (!(ok_++ % 30)) { const char *e = getenv("DM_FG_OUT"); double v = e ? atof(e) : 60; out_fps = v >= 30 && v <= 240 ? v : 60; }
    uint64_t vs = g_refresh_ns ? (uint64_t)llround(1e9 / out_fps / (double)g_refresh_ns) : 0; if (g_refresh_ns && !vs) vs = 1;
    uint64_t ref = vs * g_refresh_ns;   // one output frame
    int k = ref && period > 0 ? (int)lround(period * 1e9 / (double)ref) - 1 : 0; if (k > 2) k = 2; if (k < 0) k = 0;
    if (mode == 2 && k > 1) k = 1;   // (one frame in between: 30 -> 60)
    fg_cap_t pc0 = g_fg.pcap; g_fg.pcap = c;   // interpolation: the last real frame's snapshot, and this one's for the next
    int paired = mode == 2 && c.color;
    int ip_ok = mode != 2 || (pc0.slot >= 0 && pc0.w == c.w && pc0.h == c.h && pc0.dkind == c.dkind &&
                              paired == (pc0.color != NULL) && (!paired || pc0.color != c.color));
    vkimg_t *real = paired ? c.color : &g_fg.finimg[cur];
    int shown = 0;   // mode 2: the real frame presented
    int mv = fg_mv();
    if (c.slot < 0) g_fg.no_scene++;
    else if (!prev_ok || !ip_ok) g_fg.no_prev++;
    else if (fg_render_bufs(c.w, c.h)) {
        int go = mv >= 0 && k > 0 && g_fg.real_at;
        { int why = fg_menu(c, pc0, mode); if (go && why) { g_fg.no_menu[why]++; go = 0; } }
        if (drop) go = 0;
        int shot = go && fg_shot_prepare(c, mode);
        int trace = shot && g_fgshot.origin_size != 0;
        // where the HUD drew (the HDR picture before and after it, gfx_vk_exec.c fg_note_hdr): this real frame's, and the last one's for the interpolation
        int hl = c.ab && (mode == 1 || (pc0.slot >= 0 && pc0.ab)) && !g_fg.hl_off;
        VkDeviceSize abn = (VkDeviceSize)g_fg.ow * g_fg.oh * 8;
        VkDescriptorBufferInfo ub[2] = {{hl ? c.ab : c.buf, 0, hl ? abn : 64}, {hl && mode == 2 ? pc0.ab : hl ? c.ab : c.buf, 0, hl ? abn : 64}};
        VkDescriptorBufferInfo bi[7] = {{c.buf, 0, (VkDeviceSize)c.w * c.h * 12}, {g_fg.rb, 0, g_fg.rstride}, {g_fg.rb, g_fg.rstride, g_fg.rstride}, {g_fg.rb, 2 * g_fg.rstride, g_fg.rstride},
                                        {g_fg.mb, 0, VK_WHOLE_SIZE}, {g_fg.calb[j], 0, VK_WHOLE_SIZE}, {mode == 2 ? pc0.buf : c.buf, 0, (VkDeviceSize)c.w * c.h * 12}};
        VkImageView real_view = paired ? c.color->full : g_fg.finv[cur];
        VkImageView prev_view = paired ? pc0.color->full : g_fg.finv[cur ^ 1];
        VkDescriptorImageInfo ii[5] = {{g_fg.samp, real_view, VK_IMAGE_LAYOUT_GENERAL}, {g_fg.samp, prev_view, VK_IMAGE_LAYOUT_GENERAL},
                                       {VK_NULL_HANDLE, g_fg.genv[0], VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, g_fg.genv[1], VK_IMAGE_LAYOUT_GENERAL}, {g_fg.samp, real_view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet wr[18]; memset(wr, 0, sizeof wr);
        for (uint32_t i = 0; i < 18; i++) { wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = g_fg.set[j]; wr[i].dstBinding = i; wr[i].descriptorCount = 1; }
        for (int i = 0; i < 5; i++) { wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[i].pBufferInfo = &bi[i]; }
        wr[5].descriptorType = wr[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[5].pImageInfo = &ii[0]; wr[6].pImageInfo = &ii[1];
        wr[7].descriptorType = wr[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; wr[7].pImageInfo = &ii[2]; wr[9].pImageInfo = &ii[3];
        wr[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[8].pBufferInfo = &bi[5];
        wr[10].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[10].pBufferInfo = &bi[6];
        wr[11].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[11].pImageInfo = &ii[4];
        wr[12].descriptorType = wr[13].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[12].pBufferInfo = &ub[0]; wr[13].pBufferInfo = &ub[1];
        VkDescriptorBufferInfo mf = {g_fg.rb, 3 * g_fg.rstride, g_fg.rstride}; wr[14].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[14].pBufferInfo = &mf;
        VkDescriptorBufferInfo origin = {g_fgshot.buf, g_fgshot.origin_off, g_fgshot.origin_size};
        wr[15].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[15].pBufferInfo = trace ? &origin : &bi[5];
        VkDescriptorBufferInfo rpack = {g_fg.rb, 4 * g_fg.rstride, 2 * g_fg.rstride};
        wr[16].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[16].pBufferInfo = &rpack;
        VkDescriptorBufferInfo roff = {g_fg.rb, 6 * g_fg.rstride, 2 * g_fg.rstride};
        wr[17].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[17].pBufferInfo = &roff;
        vkUpdateDescriptorSets(V.dev, 18, wr, 0, NULL);
        fg_pc pc; memset(&pc, 0, sizeof pc);
        pc.rs[0] = (int32_t)c.w; pc.rs[1] = (int32_t)c.h; pc.os[0] = (int32_t)g_fg.ow; pc.os[1] = (int32_t)g_fg.oh;
        if (crop && crop[2] && crop[3]) memcpy(pc.crop, crop, sizeof pc.crop); else { pc.crop[2] = (int32_t)g_fg.ow; pc.crop[3] = (int32_t)g_fg.oh; }
        int splat1 = 0, calib_all = 0, epoch_clear = 0;
        { static unsigned zk; static int zstd, old_hole; if (!(zk++ % 30)) { const char *e = getenv("DM_FG_ZSTD"); zstd = e && atoi(e); e = getenv("DM_FG_HOLE"); old_hole = e && *e && !atoi(e); }
          static int mvfix; if (zk % 30 == 1) { const char *f = getenv("DM_FG_MVFIX"); mvfix = f && atoi(f); }   // DM_FG_MVFIX=1 (live): motions checked against the pictures (fg_mvfix.comp)
          // DM_FG_HUDDIM=0 (live): the HUD's translucent dark panels kept whole from the real frame (own31); DM_FG_FASTBI=0 (live): Catmull-Rom on fast motion too
          // DM_FG_GAPBG=0 (live): a gap neither real frame shows takes the next frame's occluder, as through own35 (fg_warpi.glsl)
          // DM_FG_SMOOTH=0 (live): the two cuts between blend and next frame, as through own37; DM_FG_EDGE=0 (live): the next frame's texels at a depth edge taken as any
          // DM_FG_D0CHECK=0 (live, bit 18): skip depth validation on d0; DM_FG_ZROT=0 (live, bit 19): fixed 3% temporal depth; DM_FG_SPLAT1=0 (live): two-pass splat; DM_FG_CALIB_ALL=1 (live): run fg_calib every frame
          // DM_FG_EPOCH=0 (live): the 1-pass splat's buffer cleared every real frame, as through own40; DM_FG_ZPOS=1 (live, bit 20): the depth tolerance by the
          // distance from the centre (fg_common.glsl same_depth_t); DM_FG_GAPREF=0 (live, bit 21): pure power-of-2 gap search as through own41
          // DM_FG_HUD_MOVE=0 (live, bit 24): keep moving 3D HUD (floating names) stationary at cur like fixed HUD (own53)
          // DM_FG_HUD_ANIM=0 (live, bit 25): snap opening/closing HUD straight to cur (30 fps) instead of blending (own55)
          // DM_FG_VFX_BLEND=0 (live, bit 26): snap unvectored VFX/particles (Wirebug silk, dirt/dust) to cur (30 fps) as through own54
          // DM_FG_HUD_EPS=0 (live, bit 27): mark any 1-bit HDR change as HUD (includes faint 15-px Wirebug glow aura) as through own55
          // DM_FG_HUD_SCENE=0 (live, bit 28): reject s0/s1 hitting HUD instead of reading HUD-free uic/uip scene (own57)
          static int no_dim, no_fastbi, no_gapbg, no_smooth, no_edge, no_d0check, no_zrot, no_splat1, cal_all, no_epoch, zpos, no_gapref, no_hudmov, no_hudanim, no_vfxblend, no_hudeps, no_hudscene;
          if (zk % 30 == 2) { const char *f = getenv("DM_FG_HUDDIM"); no_dim = f && *f && !atoi(f); f = getenv("DM_FG_FASTBI"); no_fastbi = f && *f && !atoi(f); f = getenv("DM_FG_GAPBG"); no_gapbg = f && *f && !atoi(f);
            f = getenv("DM_FG_SMOOTH"); no_smooth = f && *f && !atoi(f); f = getenv("DM_FG_EDGE"); no_edge = f && *f && !atoi(f);
            f = getenv("DM_FG_D0CHECK"); no_d0check = f && *f && !atoi(f); f = getenv("DM_FG_ZROT"); no_zrot = f && *f && !atoi(f);
            f = getenv("DM_FG_SPLAT1"); no_splat1 = f && *f && !atoi(f); f = getenv("DM_FG_CALIB_ALL"); cal_all = f && atoi(f) > 0; f = getenv("DM_FG_EPOCH"); no_epoch = f && *f && !atoi(f); f = getenv("DM_FG_ZPOS"); zpos = f && atoi(f) > 0; f = getenv("DM_FG_GAPREF"); no_gapref = f && *f && !atoi(f);
            f = getenv("DM_FG_HUD_MOVE"); no_hudmov = f && *f && !atoi(f); f = getenv("DM_FG_HUD_ANIM"); no_hudanim = f && *f && !atoi(f); f = getenv("DM_FG_VFX_BLEND"); no_vfxblend = f && *f && !atoi(f); f = getenv("DM_FG_HUD_EPS"); no_hudeps = f && *f && !atoi(f); f = getenv("DM_FG_HUD_SCENE"); no_hudscene = f && *f && !atoi(f); }
          splat1 = mode == 2 && g_fg.has_splat1 && !no_splat1;
          calib_all = cal_all; epoch_clear = no_epoch;
          pc.flags = c.dkind | (zstd ? 2u : 0u) | (old_hole ? 32u : 0u) | (hl ? 128u : 0u) | (mvfix ? 512u : 0u) | (no_dim ? 8192u : 0u) | (no_fastbi ? 16384u : 0u) | (no_gapbg ? 32768u : 0u) | (no_smooth ? 65536u : 0u) | (no_edge ? 131072u : 0u) | (no_d0check ? 262144u : 0u) | (no_zrot ? 524288u : 0u) | (zpos ? 1048576u : 0u) | (no_gapref ? 2097152u : 0u) | (no_hudmov ? 16777216u : 0u) | (no_hudanim ? 33554432u : 0u) | (no_vfxblend ? 67108864u : 0u) | (no_hudeps ? 134217728u : 0u) | (no_hudscene ? 268435456u : 0u); }   // DM_FG_HOLE=0 (live): the gaps filled the old way (fg_warp.comp), to compare
        pc.dofs = c.w * c.h * 2; pc.thr = 3.0f / 255; pc.maxpx = 0.3f * (float)pc.crop[2];
        VkCommandBuffer cb = g_fg.cb[j]; vkResetFences(V.dev, 1, &g_fg.fence[j]);
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &cbi); fg_full_barrier(cb);
        int timed = g_fg.tq && go;   // only a submission that generates: one that only calibrates would make the estimate look cheap
        if (timed) { vkCmdResetQueryPool(cb, g_fg.tq, FG_TQ * (uint32_t)j, FG_TQ); vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_fg.tq, FG_TQ * (uint32_t)j); g_fg.tq_n[j] = 0; g_fg.tq_j = j; }   // (after the barrier: not the game's work still running)
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg.pl, 0, 1, &g_fg.set[j], 0, NULL);
        if (mv >= 0) fg_cand(mv, pc.mvs);
        pc.gmv[0] = g_fg.gmv[0]; pc.gmv[1] = g_fg.gmv[1];
        // Once calibrated in interpolation mode (fg_warpi does not read gmv), run fg_calib only every 60 frames to save ~0.34 ms/frame (DM_FG_CALIB_ALL=1: every frame)
        int run_cal = mv < 0 || mode == 1 || calib_all || (pc.flags & 512u) || (g_fg.frames % 60 == 0);   // (512: fg_mvfix reads its gmv)
        // Batch all initial buffer fills before one transfer->compute barrier
        int run_share = !run_cal && (hl || go);   // HUD share + camera gmv every real frame (fg_menu, fg_mask, fg_warpi), the 8-candidate loops skipped
        int need_xfer = run_cal || run_share || (!hl && g_fg.counts_stale) || (go && hl && mode == 2 && !(pc.flags & 8192u)) || (go && k == 1 && !splat1);
        if (run_cal || run_share) vkCmdFillBuffer(cb, g_fg.calb[j], 0, 64, 0);
        if (!hl && g_fg.counts_stale) { vkCmdFillBuffer(cb, g_fg.mb, 0, (VkDeviceSize)g_fg.ow * g_fg.oh * 4, 0); g_fg.counts_stale = 0; }
        if (go && hl && mode == 2 && !(pc.flags & 8192u)) { vkCmdFillBuffer(cb, g_fg.mb, fg_args_at(), 4, 0); vkCmdFillBuffer(cb, g_fg.mb, fg_args_at() + 4, 8, 1); }
        if (go && k == 1) {
            if (splat1) {   // a new epoch each generation; the buffer cleared only when new, when the epoch wraps (36 min at 30 fps) or with DM_FG_EPOCH=0
                if (++g_fg.epoch > 0xffffu || g_fg.rp_fresh || epoch_clear) {
                    vkCmdFillBuffer(cb, g_fg.rb, 4 * g_fg.rstride, 2 * g_fg.rstride, 0); g_fg.epoch = 1; g_fg.rp_fresh = 0; g_fg.rp_clears++; need_xfer = 1; }
            } else { vkCmdFillBuffer(cb, g_fg.rb, 0, g_fg.rstride, 0); vkCmdFillBuffer(cb, g_fg.rb, g_fg.rstride, g_fg.rstride, 0xffffffffu); }
        }
        pc.epoch = g_fg.epoch;
        if (need_xfer) fg_xfer_barrier(cb);
        if (run_cal) { fg_dispatch_nb(cb, FGP_CALIB, &pc, 128, 72); g_fg.cal_pending[j] = 1; }
        else if (run_share) { fg_pc sp = pc; sp.flags |= 4194304u; fg_dispatch_nb(cb, FGP_CALIB, &sp, 128, 72); g_fg.cal_pending[j] = 2; }
        // The HUD's counts (fg_mask.comp), only for the mask without the HUD's capture: with it nothing reads them (0.57 ms a real frame, own29). Back to them, they
        // start from 0: stale ones would keep the real frame where the HUD stood long ago
        if (!hl) {
            fg_pc cp = pc; cp.thr = 1.5f / 255; cp.flags |= 64; fg_dispatch(cb, FGP_MASK, &cp, (uint32_t)pc.crop[2], (uint32_t)pc.crop[3]);
        } else g_fg.counts_stale = 1;
        if (mv < 0) g_fg.no_cal++; else if (!go) g_fg.no_time++;
        if (go) {
            fg_cand(mv, pc.mvs);
            if (!hl) { fg_pc mp = pc; mp.flags |= (mode == 2 ? 1u : 4u) << 12 | 2u << 16; fg_dispatch(cb, FGP_MASK, &mp, (uint32_t)pc.crop[2], (uint32_t)pc.crop[3]); }   // the HUD (fg_mask.comp): 1 frame for interpolation, 4 for extrapolation; 2 texels around
            if (hl && mode == 2) {
                fg_pc mask = pc;
                // 4096: the previous real frame's tile bits are the ones the submission before left as this frame's (the same capture), not read again
                mask.flags |= 1024u | (tiles_ab && tiles_ab == pc0.ab ? 4096u : 0u);
                // No barrier after FGP_MASK: it writes only mb[], while FGP_MVFIX/FGP_SPLATI write only rb[]. The barrier after splat synchronizes both before fill/warp.
                fg_dispatch_nb(cb, FGP_MASK, &mask, g_fg.ow, g_fg.oh); tiles_set = c.ab;
            }
            if (pc.flags & 512u) fg_dispatch(cb, FGP_MVFIX, &pc, c.w, c.h);   // the motion each texel is moved by (fg_mvfix.comp)
            uint32_t base = pc.flags;
            for (int i = 0; i < k; i++) {
                pc.delta = (float)((i + 1) * (double)ref / (period * 1e9)); pc.flags = base | (uint32_t)i << 8;
                if (k > 1) {
                    if (splat1) vkCmdFillBuffer(cb, g_fg.rb, 4 * g_fg.rstride, 2 * g_fg.rstride, 0);
                    else { vkCmdFillBuffer(cb, g_fg.rb, 0, g_fg.rstride, 0); vkCmdFillBuffer(cb, g_fg.rb, g_fg.rstride, g_fg.rstride, 0xffffffffu); }
                    fg_xfer_barrier(cb);
                }
                if (splat1) {
                    fg_dispatch(cb, FGP_SPLATI1, &pc, c.w, c.h);
                    fg_dispatch(cb, FGP_FILL1, &pc, c.w, c.h);
                } else {
                    int sp = mode == 2 ? FGP_SPLATI : FGP_SPLAT;
                    fg_dispatch(cb, sp, &pc, c.w, c.h);
                    pc.flags |= 16; fg_dispatch(cb, sp, &pc, c.w, c.h); pc.flags &= ~16u;
                    fg_dispatch(cb, FGP_FILL, &pc, c.w, c.h);
                }
                if (mode == 2 && !(pc.flags & 32u)) fg_dispatch(cb, splat1 ? FGP_GAP1 : FGP_GAP, &pc, (c.w + 1) / 2, (c.h + 1) / 2);   // the gaps' background, once a 2x2 block of the scene (fg_gap*.comp)
                if (trace) pc.flags |= FG_TRACE_ORIGIN;
                fg_dispatch(cb, mode == 2 ? (trace ? FGP_WARPIT : FGP_WARPI) : FGP_WARP, &pc, g_fg.ow, g_fg.oh);   // (the trace's own pipelines: fg_warpit.comp)
                // the texels under the next real frame's translucent HUD panels again, with the panels' darkening (fg_warph.comp: kept out of the warp, whose
                // registers it took from 13 to 16); DM_FG_HUDDIM=0 (8192): the mask marks no panel, nothing to do
                if (mode == 2 && hl && !(pc.flags & 8192u)) fg_dispatch_ind(cb, trace ? FGP_WARPHT : FGP_WARPH, &pc, 0, 0, 1);   // over the tiles fg_mask.comp listed
            }
        }
        g_fg.tq_j = -1;   // (the dispatches' timestamps end before the shots' copies: diagnostics are not the generation's cost)
        fg_full_barrier(cb);   // make generated image and buffers visible to present_window / shot copies / host reads
        if (shot) fg_shot_record(cb, c, paired ? pc0.color->img : g_fg.fin[cur ^ 1], real->img, pc.flags);
        VkResult r = vkEndCommandBuffer(cb); if (!r) r = fg_submit(cb, g_fg.fence[j]);
        g_fg.tq_on[j] = timed && !r; if (!r) g_fg.tiles_ab = tiles_set;
        if (shot && !r) fg_shot_write(j, c, &pc, ticket);
        if (r) { VKRED_ONCE(134, "[fg] generation submission: %d", r); g_fg.cal_pending[j] = 0; VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT}; vkDestroyFence(V.dev, g_fg.fence[j], NULL); vkCreateFence(V.dev, &f, NULL, &g_fg.fence[j]); go = 0; }
        if (mode == 2 && go) {   // the frame in between on the cadence, then the real one an output frame later
            // Wait for the game's frame + generation on the GPU BEFORE vkAcquireNextImageKHR so we do not hold a swapchain image away from SurfaceFlinger
            // during the 11-19 ms GPU wait (own52 hunt timers: acq 4-17 ms drove 85-102 ms vs 61-72 ms with acq ~0 ms). Also read calb[j] right away so
            // gmv and HUD share (fg_menu) lag by 1 real frame instead of 2. DM_VK_PRESENT_PREWAIT=0 (live): off
            if (present_wait_on() && prewait_on()) {
                uint64_t w0 = mono_ns();
                int ok = vkWaitForFences(V.dev, 1, &g_fg.fence[j], VK_TRUE, 250000000ull) == VK_SUCCESS;
                g_pt_gpu += mono_ns() - w0;
                if (ok) {
                    g_present_gpu_done = 1;
                    if (g_fg.cal_pending[j]) { fg_calib_read(j); g_fg.cal_pending[j] = 0; }
                }
            }
            present_window(&g_fg.gen[0], crop, period, 0, 1); g_fg.made++;
            g_fg.want_at = g_fg.real_at + ref; present_window(real, crop, -1, ticket, 0); shown = 1;
        }
        for (int i = 0; mode == 1 && go && i < k; i++) { g_fg.want_at = g_fg.real_at + (uint64_t)(i + 1) * ref; present_window(&g_fg.gen[i], crop, -1, 0, 1); g_fg.made++; }   // (the counter shows what the screen shows)
        g_fg.want_at = 0;
    }
    if (mode == 2 && !shown && drop != 1) present_window(real, crop, period, ticket, 0);   // no frame in between: show the real one from its copy
    if (!(g_fg.frames % 600)) {
        float s[2]; fg_cand(mv >= 0 ? mv : 0, s);
        VKLOG("[fg] camera motion on far geometry: %.1f, %.1f texels a game frame (%u samples)", g_fg.gmv[0] * g_fg.ow, g_fg.gmv[1] * g_fg.oh, g_fg.gmv_n);
        VKLOG("[fg] HUD from the HDR picture before and after it: %s, the HUD's share of the picture %.1f%%", g_fg.hl_off ? "given up" : g_fg.ui_last > 0 ? "yes" : "none seen", 100 * g_fg.ui_last);
        VKLOG("[fg] last 600 real frames: %llu generated attempts; none after: no scene pass %llu, no last picture %llu, vectors not calibrated %llu, no display time %llu; vectors: candidate %d (x %+g, y %+g), last calibration error %.4f against %.4f with no motion",
              (unsigned long long)g_fg.made, (unsigned long long)g_fg.no_scene, (unsigned long long)g_fg.no_prev, (unsigned long long)g_fg.no_cal, (unsigned long long)g_fg.no_time, mv, s[0], s[1], mv >= 0 ? g_fg.last[mv] : 0.0, g_fg.last[8]);
        if (g_fg.has_splat1) VKLOG("[fg] 1-pass splat: epoch %u, its buffer cleared %u times in the last 600 real frames (DM_FG_EPOCH=0: every one)", g_fg.epoch, g_fg.rp_clears);
        g_fg.rp_clears = 0;
        VKLOG("[fg] menus and full-screen UI (DM_FG_MENU), real frames with no frame in between: no exact HUD %llu, drawn over after the final pass %llu, the HUD's share %llu, held after %llu; final pass draws 1/2/3-9/10+: %u %u %u %u, passes after it %u; the HUD's share now %.1f%%",
              (unsigned long long)g_fg.no_menu[1], (unsigned long long)g_fg.no_menu[2], (unsigned long long)g_fg.no_menu[3], (unsigned long long)g_fg.no_menu[4],
              g_fg.fd_hist[0], g_fg.fd_hist[1], g_fg.fd_hist[2], g_fg.fd_hist[3], g_fg.over_n, 100 * g_fg.ui_now);
        memset(g_fg.no_menu, 0, sizeof g_fg.no_menu); memset(g_fg.fd_hist, 0, sizeof g_fg.fd_hist); g_fg.over_n = 0;
        g_fg.made = g_fg.no_scene = g_fg.no_prev = g_fg.no_cal = g_fg.no_time = 0;
        VKLOG("[fg] generation GPU time: %.2f ms a real frame (%u timed), the latest %.2f ms; counted in the frame's GPU time for the dynamic resolution and the T4",
              g_fg.gpu_n ? g_fg.gpu_sum / g_fg.gpu_n / 1e6 : 0.0, g_fg.gpu_n, __atomic_load_n(&g_fg.gpu_ns, __ATOMIC_RELAXED) / 1e6);
        { double q = g_fg.gpu_n ? 1e6 * g_fg.gpu_n : 1, *s = g_fg.st_sum;
          VKLOG("[fg] generation GPU time by stage (ms a real frame, each with the fills before it): calibration %.2f, HUD counts %.2f, HUD mask %.2f, vector check %.2f, splat %.2f, fill %.2f, gaps %.2f, warp %.2f, HUD panels %.2f",
                s[FGP_CALIB] / q, s[FGP_N] / q, s[FGP_MASK] / q, s[FGP_MVFIX] / q, (s[FGP_SPLAT] + s[FGP_SPLATI] + s[FGP_SPLATI1]) / q, (s[FGP_FILL] + s[FGP_FILL1]) / q, (s[FGP_GAP] + s[FGP_GAP1]) / q, (s[FGP_WARP] + s[FGP_WARPI] + s[FGP_WARPIT]) / q, (s[FGP_WARPH] + s[FGP_WARPHT]) / q);
          memset(g_fg.st_sum, 0, sizeof g_fg.st_sum); }
        g_fg.gpu_sum = 0; g_fg.gpu_n = 0;
    }
}
