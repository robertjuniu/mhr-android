// Android port, Vulkan backend: device, memory pools, submissions, completion (see gfx_vk.h).
//   Memory pools: NVN gives the GPU the game's own memory (GPU address = CPU address). Each pool's pages are replaced by an AHardwareBuffer mapped at the same
//   address (its dma-buf mmapped MAP_FIXED, contents copied over), and the same AHardwareBuffer is imported as a VkBuffer: the game's pointer is GPU memory,
//   CPU-cached and coherent on Adreno (measured: probes/vkzc.c). A pool the allocator refuses keeps its anonymous pages and gets a GPU copy refreshed before
//   every submission (vk_pools_sync), correct but slow, reported once.
//   Submissions: a ring of slots, each with a command pool (upload + main command buffers), descriptor pools, scratch memory and objects freed once the GPU has
//   passed it. A submission signals a timeline semaphore with its fence; a completion thread waits for it and then applies what the CPU may see of its work
//   (event writes, counter reports), as nvn_mtl.m does in its completion handler.
#define _GNU_SOURCE
#include "gfx_vk.h"
#include "nvn_hmap.h"
#include "nvn_dirty.h"
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define VK_DEF(f) PFN_##f f;
VK_FNS(VK_DEF) VK_DEV_FNS(VK_DEF)
// bar-dedupe: a stamp bumped by every recorded command (all vkCmd* pointers and command buffer begin/end/reset are wrapped once at init)
static PFN_vkGetImageMemoryRequirements2 scene_requirements;
static uint64_t g_rec_stamp; static int g_bd_on; uint64_t g_bd_dropped, g_bd_kept;
int vk_dq_on(void); uint64_t vk_dq_stamp(void);
static PFN_vkResetCommandBuffer bd_real_vkResetCommandBuffer;
static VkResult VKAPI_CALL bd_vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags) { g_rec_stamp++; return bd_real_vkResetCommandBuffer(commandBuffer, flags); }
static PFN_vkBeginCommandBuffer bd_real_vkBeginCommandBuffer;
static VkResult VKAPI_CALL bd_vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo) { g_rec_stamp++; return bd_real_vkBeginCommandBuffer(commandBuffer, pBeginInfo); }
static PFN_vkEndCommandBuffer bd_real_vkEndCommandBuffer;
static VkResult VKAPI_CALL bd_vkEndCommandBuffer(VkCommandBuffer commandBuffer) { g_rec_stamp++; return bd_real_vkEndCommandBuffer(commandBuffer); }
static PFN_vkCmdPipelineBarrier bd_real_vkCmdPipelineBarrier;
static void VKAPI_CALL bd_vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) { g_rec_stamp++; bd_real_vkCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers); }
static PFN_vkCmdCopyBuffer bd_real_vkCmdCopyBuffer;
static void VKAPI_CALL bd_vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy* pRegions) { g_rec_stamp++; bd_real_vkCmdCopyBuffer(commandBuffer, srcBuffer, dstBuffer, regionCount, pRegions); }
static PFN_vkCmdCopyBufferToImage bd_real_vkCmdCopyBufferToImage;
static void VKAPI_CALL bd_vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy* pRegions) { g_rec_stamp++; bd_real_vkCmdCopyBufferToImage(commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount, pRegions); }
void vk_ds_read_img(VkImage i);   // (gfx_vk_exec.cumul.c: G8's measure, a copy, blit or resolve source is a read)
static PFN_vkCmdCopyImageToBuffer bd_real_vkCmdCopyImageToBuffer;
static void VKAPI_CALL bd_vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy* pRegions) { vk_ds_read_img(srcImage); g_rec_stamp++; bd_real_vkCmdCopyImageToBuffer(commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions); }
static PFN_vkCmdCopyImage bd_real_vkCmdCopyImage;
static void VKAPI_CALL bd_vkCmdCopyImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy* pRegions) { vk_ds_read_img(srcImage); g_rec_stamp++; bd_real_vkCmdCopyImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions); }
static PFN_vkCmdBlitImage bd_real_vkCmdBlitImage;
static void VKAPI_CALL bd_vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter) { vk_ds_read_img(srcImage); g_rec_stamp++; bd_real_vkCmdBlitImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter); }
static PFN_vkCmdFillBuffer bd_real_vkCmdFillBuffer;
static void VKAPI_CALL bd_vkCmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data) { g_rec_stamp++; bd_real_vkCmdFillBuffer(commandBuffer, dstBuffer, dstOffset, size, data); }
static PFN_vkCmdUpdateBuffer bd_real_vkCmdUpdateBuffer;
static void VKAPI_CALL bd_vkCmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize dataSize, const void* pData) { g_rec_stamp++; bd_real_vkCmdUpdateBuffer(commandBuffer, dstBuffer, dstOffset, dataSize, pData); }
static PFN_vkCmdClearColorImage bd_real_vkCmdClearColorImage;
static void VKAPI_CALL bd_vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearColorValue* pColor, uint32_t rangeCount, const VkImageSubresourceRange* pRanges) { g_rec_stamp++; bd_real_vkCmdClearColorImage(commandBuffer, image, imageLayout, pColor, rangeCount, pRanges); }
static PFN_vkCmdClearDepthStencilImage bd_real_vkCmdClearDepthStencilImage;
static void VKAPI_CALL bd_vkCmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearDepthStencilValue* pDepthStencil, uint32_t rangeCount, const VkImageSubresourceRange* pRanges) { g_rec_stamp++; bd_real_vkCmdClearDepthStencilImage(commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges); }
static PFN_vkCmdClearAttachments bd_real_vkCmdClearAttachments;
static void VKAPI_CALL bd_vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount, const VkClearAttachment* pAttachments, uint32_t rectCount, const VkClearRect* pRects) { g_rec_stamp++; bd_real_vkCmdClearAttachments(commandBuffer, attachmentCount, pAttachments, rectCount, pRects); }
static PFN_vkCmdResolveImage bd_real_vkCmdResolveImage;
static void VKAPI_CALL bd_vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve* pRegions) { vk_ds_read_img(srcImage); g_rec_stamp++; bd_real_vkCmdResolveImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions); }
static PFN_vkCmdBeginRenderPass bd_real_vkCmdBeginRenderPass;
static void VKAPI_CALL bd_vkCmdBeginRenderPass(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents) { g_rec_stamp++; bd_real_vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents); }
static PFN_vkCmdEndRenderPass bd_real_vkCmdEndRenderPass;
static void VKAPI_CALL bd_vkCmdEndRenderPass(VkCommandBuffer commandBuffer) { g_rec_stamp++; bd_real_vkCmdEndRenderPass(commandBuffer); }
static PFN_vkCmdBeginRendering bd_real_vkCmdBeginRendering;
static void VKAPI_CALL bd_vkCmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo) { g_rec_stamp++; bd_real_vkCmdBeginRendering(commandBuffer, pRenderingInfo); }
static PFN_vkCmdEndRendering bd_real_vkCmdEndRendering;
static void VKAPI_CALL bd_vkCmdEndRendering(VkCommandBuffer commandBuffer) { g_rec_stamp++; bd_real_vkCmdEndRendering(commandBuffer); }
static PFN_vkCmdBindPipeline bd_real_vkCmdBindPipeline;
static void VKAPI_CALL bd_vkCmdBindPipeline(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline) { g_rec_stamp++; bd_real_vkCmdBindPipeline(commandBuffer, pipelineBindPoint, pipeline); }
static PFN_vkCmdBindDescriptorSets bd_real_vkCmdBindDescriptorSets;
static void VKAPI_CALL bd_vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets, uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets) { g_rec_stamp++; bd_real_vkCmdBindDescriptorSets(commandBuffer, pipelineBindPoint, layout, firstSet, descriptorSetCount, pDescriptorSets, dynamicOffsetCount, pDynamicOffsets); }
static PFN_vkCmdBindVertexBuffers bd_real_vkCmdBindVertexBuffers;
static void VKAPI_CALL bd_vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets) { g_rec_stamp++; bd_real_vkCmdBindVertexBuffers(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets); }
static PFN_vkCmdBindIndexBuffer bd_real_vkCmdBindIndexBuffer;
static void VKAPI_CALL bd_vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType) { g_rec_stamp++; bd_real_vkCmdBindIndexBuffer(commandBuffer, buffer, offset, indexType); }
static PFN_vkCmdSetViewport bd_real_vkCmdSetViewport;
static void VKAPI_CALL bd_vkCmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports) { g_rec_stamp++; bd_real_vkCmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports); }
static PFN_vkCmdSetScissor bd_real_vkCmdSetScissor;
static void VKAPI_CALL bd_vkCmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D* pScissors) { g_rec_stamp++; bd_real_vkCmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors); }
static PFN_vkCmdSetBlendConstants bd_real_vkCmdSetBlendConstants;
static void VKAPI_CALL bd_vkCmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4]) { g_rec_stamp++; bd_real_vkCmdSetBlendConstants(commandBuffer, blendConstants); }
static PFN_vkCmdSetStencilReference bd_real_vkCmdSetStencilReference;
static void VKAPI_CALL bd_vkCmdSetStencilReference(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t reference) { g_rec_stamp++; bd_real_vkCmdSetStencilReference(commandBuffer, faceMask, reference); }
static PFN_vkCmdSetStencilCompareMask bd_real_vkCmdSetStencilCompareMask;
static void VKAPI_CALL bd_vkCmdSetStencilCompareMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t compareMask) { g_rec_stamp++; bd_real_vkCmdSetStencilCompareMask(commandBuffer, faceMask, compareMask); }
static PFN_vkCmdSetStencilWriteMask bd_real_vkCmdSetStencilWriteMask;
static void VKAPI_CALL bd_vkCmdSetStencilWriteMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t writeMask) { g_rec_stamp++; bd_real_vkCmdSetStencilWriteMask(commandBuffer, faceMask, writeMask); }
static PFN_vkCmdSetDepthBias bd_real_vkCmdSetDepthBias;
static void VKAPI_CALL bd_vkCmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor, float depthBiasClamp, float depthBiasSlopeFactor) { g_rec_stamp++; bd_real_vkCmdSetDepthBias(commandBuffer, depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor); }
static PFN_vkCmdSetLineWidth bd_real_vkCmdSetLineWidth;
static void VKAPI_CALL bd_vkCmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth) { g_rec_stamp++; bd_real_vkCmdSetLineWidth(commandBuffer, lineWidth); }
static PFN_vkCmdDraw bd_real_vkCmdDraw;
static void VKAPI_CALL bd_vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) { g_rec_stamp++; bd_real_vkCmdDraw(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance); }
static PFN_vkCmdPushConstants bd_real_vkCmdPushConstants;
static void VKAPI_CALL bd_vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout, VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size, const void* pValues) { g_rec_stamp++; bd_real_vkCmdPushConstants(commandBuffer, layout, stageFlags, offset, size, pValues); }
static PFN_vkCmdDrawIndexed bd_real_vkCmdDrawIndexed;
static void VKAPI_CALL bd_vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) { g_rec_stamp++; bd_real_vkCmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance); }
static PFN_vkCmdDrawIndirect bd_real_vkCmdDrawIndirect;
static void VKAPI_CALL bd_vkCmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) { g_rec_stamp++; bd_real_vkCmdDrawIndirect(commandBuffer, buffer, offset, drawCount, stride); }
static PFN_vkCmdDrawIndexedIndirect bd_real_vkCmdDrawIndexedIndirect;
static void VKAPI_CALL bd_vkCmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride) { g_rec_stamp++; bd_real_vkCmdDrawIndexedIndirect(commandBuffer, buffer, offset, drawCount, stride); }
static PFN_vkCmdDrawIndirectCount bd_real_vkCmdDrawIndirectCount;
static void VKAPI_CALL bd_vkCmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) { g_rec_stamp++; bd_real_vkCmdDrawIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride); }
static PFN_vkCmdDrawIndexedIndirectCount bd_real_vkCmdDrawIndexedIndirectCount;
static void VKAPI_CALL bd_vkCmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride) { g_rec_stamp++; bd_real_vkCmdDrawIndexedIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride); }
static PFN_vkCmdDispatch bd_real_vkCmdDispatch;
static void VKAPI_CALL bd_vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) { g_rec_stamp++; bd_real_vkCmdDispatch(commandBuffer, groupCountX, groupCountY, groupCountZ); }
static PFN_vkCmdDispatchIndirect bd_real_vkCmdDispatchIndirect;
static void VKAPI_CALL bd_vkCmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset) { g_rec_stamp++; bd_real_vkCmdDispatchIndirect(commandBuffer, buffer, offset); }
static PFN_vkCmdResetQueryPool bd_real_vkCmdResetQueryPool;
static void VKAPI_CALL bd_vkCmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount) { g_rec_stamp++; bd_real_vkCmdResetQueryPool(commandBuffer, queryPool, firstQuery, queryCount); }
static PFN_vkCmdWriteTimestamp bd_real_vkCmdWriteTimestamp;
static void VKAPI_CALL bd_vkCmdWriteTimestamp(VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool, uint32_t query) { g_rec_stamp++; bd_real_vkCmdWriteTimestamp(commandBuffer, pipelineStage, queryPool, query); }
static PFN_vkCmdBindTransformFeedbackBuffersEXT bd_real_vkCmdBindTransformFeedbackBuffersEXT;
static void VKAPI_CALL bd_vkCmdBindTransformFeedbackBuffersEXT(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes) { g_rec_stamp++; bd_real_vkCmdBindTransformFeedbackBuffersEXT(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets, pSizes); }
static PFN_vkCmdBeginTransformFeedbackEXT bd_real_vkCmdBeginTransformFeedbackEXT;
static void VKAPI_CALL bd_vkCmdBeginTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer* pCounterBuffers, const VkDeviceSize* pCounterBufferOffsets) { g_rec_stamp++; bd_real_vkCmdBeginTransformFeedbackEXT(commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets); }
static PFN_vkCmdEndTransformFeedbackEXT bd_real_vkCmdEndTransformFeedbackEXT;
static void VKAPI_CALL bd_vkCmdEndTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer* pCounterBuffers, const VkDeviceSize* pCounterBufferOffsets) { g_rec_stamp++; bd_real_vkCmdEndTransformFeedbackEXT(commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets); }
static PFN_vkCmdDrawIndirectByteCountEXT bd_real_vkCmdDrawIndirectByteCountEXT;
static void VKAPI_CALL bd_vkCmdDrawIndirectByteCountEXT(VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance, VkBuffer counterBuffer, VkDeviceSize counterBufferOffset, uint32_t counterOffset, uint32_t vertexStride) { g_rec_stamp++; bd_real_vkCmdDrawIndirectByteCountEXT(commandBuffer, instanceCount, firstInstance, counterBuffer, counterBufferOffset, counterOffset, vertexStride); }
static void bd_install(void) {
    const char *e = getenv("DM_VK_BAR_DEDUPE"), *mt = getenv("DM_VK_MT_REPLAY"); g_bd_on = !(e && !atoi(e));
    // Under DM_VK_MT_REPLAY=1, vk_img_barrier_all tracks vk_dq_stamp() synchronously on the producer thread without wrapping all vkCmd* pointers twice.
    if (!g_bd_on || (mt && atoi(mt) > 0)) return;
    bd_real_vkResetCommandBuffer = vkResetCommandBuffer; vkResetCommandBuffer = bd_vkResetCommandBuffer;
    bd_real_vkBeginCommandBuffer = vkBeginCommandBuffer; vkBeginCommandBuffer = bd_vkBeginCommandBuffer;
    bd_real_vkEndCommandBuffer = vkEndCommandBuffer; vkEndCommandBuffer = bd_vkEndCommandBuffer;
    bd_real_vkCmdPipelineBarrier = vkCmdPipelineBarrier; vkCmdPipelineBarrier = bd_vkCmdPipelineBarrier;
    bd_real_vkCmdCopyBuffer = vkCmdCopyBuffer; vkCmdCopyBuffer = bd_vkCmdCopyBuffer;
    bd_real_vkCmdCopyBufferToImage = vkCmdCopyBufferToImage; vkCmdCopyBufferToImage = bd_vkCmdCopyBufferToImage;
    bd_real_vkCmdCopyImageToBuffer = vkCmdCopyImageToBuffer; vkCmdCopyImageToBuffer = bd_vkCmdCopyImageToBuffer;
    bd_real_vkCmdCopyImage = vkCmdCopyImage; vkCmdCopyImage = bd_vkCmdCopyImage;
    bd_real_vkCmdBlitImage = vkCmdBlitImage; vkCmdBlitImage = bd_vkCmdBlitImage;
    bd_real_vkCmdFillBuffer = vkCmdFillBuffer; vkCmdFillBuffer = bd_vkCmdFillBuffer;
    bd_real_vkCmdUpdateBuffer = vkCmdUpdateBuffer; vkCmdUpdateBuffer = bd_vkCmdUpdateBuffer;
    bd_real_vkCmdClearColorImage = vkCmdClearColorImage; vkCmdClearColorImage = bd_vkCmdClearColorImage;
    bd_real_vkCmdClearDepthStencilImage = vkCmdClearDepthStencilImage; vkCmdClearDepthStencilImage = bd_vkCmdClearDepthStencilImage;
    bd_real_vkCmdClearAttachments = vkCmdClearAttachments; vkCmdClearAttachments = bd_vkCmdClearAttachments;
    bd_real_vkCmdResolveImage = vkCmdResolveImage; vkCmdResolveImage = bd_vkCmdResolveImage;
    bd_real_vkCmdBeginRenderPass = vkCmdBeginRenderPass; vkCmdBeginRenderPass = bd_vkCmdBeginRenderPass;
    bd_real_vkCmdEndRenderPass = vkCmdEndRenderPass; vkCmdEndRenderPass = bd_vkCmdEndRenderPass;
    bd_real_vkCmdBeginRendering = vkCmdBeginRendering; vkCmdBeginRendering = bd_vkCmdBeginRendering;
    bd_real_vkCmdEndRendering = vkCmdEndRendering; vkCmdEndRendering = bd_vkCmdEndRendering;
    bd_real_vkCmdBindPipeline = vkCmdBindPipeline; vkCmdBindPipeline = bd_vkCmdBindPipeline;
    bd_real_vkCmdBindDescriptorSets = vkCmdBindDescriptorSets; vkCmdBindDescriptorSets = bd_vkCmdBindDescriptorSets;
    bd_real_vkCmdBindVertexBuffers = vkCmdBindVertexBuffers; vkCmdBindVertexBuffers = bd_vkCmdBindVertexBuffers;
    bd_real_vkCmdBindIndexBuffer = vkCmdBindIndexBuffer; vkCmdBindIndexBuffer = bd_vkCmdBindIndexBuffer;
    bd_real_vkCmdSetViewport = vkCmdSetViewport; vkCmdSetViewport = bd_vkCmdSetViewport;
    bd_real_vkCmdSetScissor = vkCmdSetScissor; vkCmdSetScissor = bd_vkCmdSetScissor;
    bd_real_vkCmdSetBlendConstants = vkCmdSetBlendConstants; vkCmdSetBlendConstants = bd_vkCmdSetBlendConstants;
    bd_real_vkCmdSetStencilReference = vkCmdSetStencilReference; vkCmdSetStencilReference = bd_vkCmdSetStencilReference;
    bd_real_vkCmdSetStencilCompareMask = vkCmdSetStencilCompareMask; vkCmdSetStencilCompareMask = bd_vkCmdSetStencilCompareMask;
    bd_real_vkCmdSetStencilWriteMask = vkCmdSetStencilWriteMask; vkCmdSetStencilWriteMask = bd_vkCmdSetStencilWriteMask;
    bd_real_vkCmdSetDepthBias = vkCmdSetDepthBias; vkCmdSetDepthBias = bd_vkCmdSetDepthBias;
    bd_real_vkCmdSetLineWidth = vkCmdSetLineWidth; vkCmdSetLineWidth = bd_vkCmdSetLineWidth;
    bd_real_vkCmdDraw = vkCmdDraw; vkCmdDraw = bd_vkCmdDraw;
    bd_real_vkCmdPushConstants = vkCmdPushConstants; vkCmdPushConstants = bd_vkCmdPushConstants;
    bd_real_vkCmdDrawIndexed = vkCmdDrawIndexed; vkCmdDrawIndexed = bd_vkCmdDrawIndexed;
    bd_real_vkCmdDrawIndirect = vkCmdDrawIndirect; vkCmdDrawIndirect = bd_vkCmdDrawIndirect;
    bd_real_vkCmdDrawIndexedIndirect = vkCmdDrawIndexedIndirect; vkCmdDrawIndexedIndirect = bd_vkCmdDrawIndexedIndirect;
    bd_real_vkCmdDrawIndirectCount = vkCmdDrawIndirectCount; vkCmdDrawIndirectCount = bd_vkCmdDrawIndirectCount;
    bd_real_vkCmdDrawIndexedIndirectCount = vkCmdDrawIndexedIndirectCount; vkCmdDrawIndexedIndirectCount = bd_vkCmdDrawIndexedIndirectCount;
    bd_real_vkCmdDispatch = vkCmdDispatch; vkCmdDispatch = bd_vkCmdDispatch;
    bd_real_vkCmdDispatchIndirect = vkCmdDispatchIndirect; vkCmdDispatchIndirect = bd_vkCmdDispatchIndirect;
    bd_real_vkCmdResetQueryPool = vkCmdResetQueryPool; vkCmdResetQueryPool = bd_vkCmdResetQueryPool;
    bd_real_vkCmdWriteTimestamp = vkCmdWriteTimestamp; vkCmdWriteTimestamp = bd_vkCmdWriteTimestamp;
    bd_real_vkCmdBindTransformFeedbackBuffersEXT = vkCmdBindTransformFeedbackBuffersEXT; vkCmdBindTransformFeedbackBuffersEXT = bd_vkCmdBindTransformFeedbackBuffersEXT;
    bd_real_vkCmdBeginTransformFeedbackEXT = vkCmdBeginTransformFeedbackEXT; vkCmdBeginTransformFeedbackEXT = bd_vkCmdBeginTransformFeedbackEXT;
    bd_real_vkCmdEndTransformFeedbackEXT = vkCmdEndTransformFeedbackEXT; vkCmdEndTransformFeedbackEXT = bd_vkCmdEndTransformFeedbackEXT;
    bd_real_vkCmdDrawIndirectByteCountEXT = vkCmdDrawIndirectByteCountEXT; vkCmdDrawIndirectByteCountEXT = bd_vkCmdDrawIndirectByteCountEXT;
}
static PFN_vkGetInstanceProcAddr p_vkGetInstanceProcAddr;
vkdev_t V;
pthread_mutex_t g_vk_queue_mu = PTHREAD_MUTEX_INITIALIZER;   // VkQueue access is externally synchronized: submissions and presents

// DM_VK_MEM_DIAG=1 at startup: observe copied-pool costs without changing memory protection or rendering.
static int mem_diag_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) { const char *e = getenv("DM_VK_MEM_DIAG"); on = e && atoi(e); }
    return on;
}
static uint64_t mem_diag_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void mem_diag_zc(unsigned stage, const char *name, uint64_t size, const char *kind, int error) {
    if (!mem_diag_on()) return;
    static _Atomic unsigned seen;
    if (atomic_fetch_or(&seen, 1u << stage) & (1u << stage)) return;
    VKLOG("[memdiag] zero-copy failed at %s: %s=%d, size=%llu, page_size=%d", name, kind, error, (unsigned long long)size, getpagesize());
}
static void mem_diag_note(unsigned phase, uint64_t start, uint64_t bytes) {
    static const char *const names[] = {"completion-wait", "cpu-to-gpu", "gpu-to-cpu", "pool-flush", "pool-invalidate", "merge-scan", "sync-scan", "sync-protect", "sync-upload", "sync-baseline"};
    static _Thread_local struct { uint64_t calls, ns, bytes, last; } stats[10];
    uint64_t end = mem_diag_ns(), elapsed = end - start;
    stats[phase].calls++; stats[phase].ns += elapsed; stats[phase].bytes += bytes;
    if (stats[phase].calls > 3 && end - stats[phase].last < 1000000000ull) return;
    uint64_t faults, preps; nvn_dirty_stats(&faults, &preps);
    // These page counts are process-wide, may overlap other threads, and are not SIGSEGV event counts.
    VKLOG("[memdiag] %s: last %.2f ms / %.2f MiB, mean %.2f ms / %.2f MiB (%llu calls); process fault-released-pages=%llu prep-pages=%llu",
          names[phase], elapsed / 1e6, bytes / 1048576.0, stats[phase].ns / 1e6 / stats[phase].calls,
          stats[phase].bytes / 1048576.0 / stats[phase].calls, (unsigned long long)stats[phase].calls,
          (unsigned long long)faults, (unsigned long long)preps);
    stats[phase].last = end;
}

static void mem_diag_copyback(uint64_t total, uint64_t invalidate, uint64_t calls, uint64_t bytes) {
    static _Thread_local uint64_t n, last, total_ns, invalidate_ns, total_bytes;
    n++; total_ns += total; invalidate_ns += invalidate; total_bytes += bytes;
    uint64_t now = mem_diag_ns(); if (n > 3 && now - last < 1000000000ull) return;
    last = now;
    // Invalidation includes its existing wrapper diagnostics; bytes are logical ranges, not allocation padding.
    VKLOG("[memdiag] copyback-breakdown: last total %.2f ms, invalidate %.2f ms (%.1f%%, %llu calls / %.2f MiB), other %.2f ms; mean total %.2f ms, invalidate %.2f ms (%.1f%%, %.2f MiB), %llu submissions",
        total / 1e6, invalidate / 1e6, total ? 100.0 * invalidate / total : 0.0,
        (unsigned long long)calls, bytes / 1048576.0, (total - invalidate) / 1e6,
        total_ns / 1e6 / n, invalidate_ns / 1e6 / n, total_ns ? 100.0 * invalidate_ns / total_ns : 0.0,
        total_bytes / 1048576.0 / n, (unsigned long long)n);
}

static void mem_diag_baselines(const uint64_t count[4], const uint64_t bytes[4]) {
    static _Thread_local uint64_t calls, last, total_count[4], total_bytes[4];
    for (int i = 0; i < 4; i++) { total_count[i] += count[i]; total_bytes[i] += bytes[i]; }
    uint64_t now = mem_diag_ns(); if (++calls > 3 && now - last < 1000000000ull) return;
    last = now;
    static const char *const names[] = {"resync", "untracked", "incomplete-uncached", "incomplete-other"};
    for (int i = 0; i < 4; i++) VKLOG("[memdiag] baseline-reason %s: last %llu copies / %.2f MiB; total %llu copies / %.2f MiB (%llu syncs)",
        names[i], (unsigned long long)count[i], bytes[i] / 1048576.0, (unsigned long long)total_count[i], total_bytes[i] / 1048576.0, (unsigned long long)calls);
}

uint32_t vk_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (V.mem.memoryTypes[i].propertyFlags & want) == want && !(V.mem.memoryTypes[i].propertyFlags & avoid)) return i;
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) if ((bits >> i & 1) && (V.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
static void mem_diag_pool(uint64_t size, uint32_t bits, uint32_t selected) {
    if (!mem_diag_on()) return;
    VkMemoryPropertyFlags flags = V.mem.memoryTypes[selected].propertyFlags;
    uint32_t cached = vk_mem_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
    VKLOG("[memdiag] copied buffer %.2f MiB: allowed-types %#x, selected type %u flags %#x (host-cached %s); cached candidate %d (candidate lookup only)",
        size / 1048576.0, bits, selected, flags, flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "yes" : "no", cached == UINT32_MAX ? -1 : (int)cached);
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1; return 0; }
static int is_on(const char *const *on, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(on[i], name)) return 1; return 0; }
// a feature struct as vk_init queries it (sType, pNext, then VkBool32s; the largest, descriptor indexing, has 20); featx: its VkBool32s, all off if it is not chained
typedef struct { VkBaseOutStructure h; VkBool32 b[24]; } featx_t;
static VkBool32 *featx(featx_t *x, uint32_t n, VkStructureType s) { static VkBool32 off[24]; for (uint32_t i = 0; i < n; i++) if (x[i].h.sType == s) return x[i].b; return off; }   // (off: only 0 is written to it)

static void completion_start(void);
static void slots_init(void);
static VKAPI_ATTR VkBool32 VKAPI_CALL vk_validation_msg(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
    (void)type; (void)u;   // each distinct message ID logged its first 3 times
    enum { NID = 512 }; static int32_t ids[NID]; static uint8_t cnt[NID]; static int nid; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu); int k = 0; for (; k < nid; k++) if (ids[k] == d->messageIdNumber) break;
    if (k == nid && nid < NID) ids[nid++] = d->messageIdNumber;
    int show = k < NID && cnt[k] < 3; if (k < NID && cnt[k] < 255) cnt[k]++; pthread_mutex_unlock(&mu);
    if (show) VKLOG("[RED] validation %s: %s", sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "error" : "warning", d->pMessage);
    return VK_FALSE;
}

const char *g_vk_custom_drv;   // the DM_VK_DRIVER library when it loaded, else NULL (the system's driver)
// The file of an app-carried driver is named by its library, its version and the first 4 bytes of its pipelineCacheUUID: DD-Turnip v0.7.0 and Turnip Gen8 V39
// are both Mesa 27.0.0-devel, driverVersion 0x06863063, and would have shared one file (each build rejects the other's data and then overwrites the file). A file
// under the older name (without the UUID) whose header carries this driver's UUID is renamed to the new name, so the cache already built is kept
static void pcache_path(char *b, size_t n, const char *root) {
    if (!g_vk_custom_drv) { snprintf(b, n, "%s/vk_pipeline_cache.bin", root); return; }
    const uint8_t *u = V.props.pipelineCacheUUID;
    snprintf(b, n, "%s/vk_pipeline_cache.%s.%08x.%02x%02x%02x%02x.bin", root, g_vk_custom_drv, V.props.driverVersion, u[0], u[1], u[2], u[3]);
    if (access(b, F_OK) == 0) return;
    char old[1024]; snprintf(old, sizeof old, "%s/vk_pipeline_cache.%s.%08x.bin", root, g_vk_custom_drv, V.props.driverVersion);
    FILE *f = fopen(old, "rb"); uint8_t h[32]; size_t r = f ? fread(h, 1, sizeof h, f) : 0; if (f) fclose(f);
    if (r == sizeof h && !memcmp(h + 16, u, VK_UUID_SIZE) && !rename(old, b)) VKLOG("pipeline cache: %s kept as %s (the same driver build)", old, b);
}
// Whether a driver offers a Vulkan 1.3 GPU (DM_VK_DRIVER: a Turnip built for another Adreno generation loads and then has none)
static int drv_has_gpu(PFN_vkGetInstanceProcAddr g) {
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)g(NULL, "vkCreateInstance"); VkInstance in; int ok = 0;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dmhost", 1, "nxnative", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (!ci || ci(&ici, NULL, &in)) return 0;
    PFN_vkEnumeratePhysicalDevices ep = (PFN_vkEnumeratePhysicalDevices)g(in, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties gp = (PFN_vkGetPhysicalDeviceProperties)g(in, "vkGetPhysicalDeviceProperties");
    PFN_vkDestroyInstance di = (PFN_vkDestroyInstance)g(in, "vkDestroyInstance");
    VkPhysicalDevice pd[8]; uint32_t n = 8;
    if (ep && gp && ep(in, &n, pd) >= 0) for (uint32_t i = 0; i < n && !ok; i++) { VkPhysicalDeviceProperties p; gp(pd[i], &p); ok = p.apiVersion >= VK_API_VERSION_1_3;
        VKLOG("DM_VK_DRIVER: %s, Vulkan %u.%u, driver version 0x%x", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), p.driverVersion); }
    if (di) di(in, NULL);
    return ok;
}

void vk_init(void) {
    static int done; if (done) return; done = 1;
    // DM_VK_DRIVER=<library>: a Vulkan driver the APK carries (Mesa's Turnip for Adreno; porter --vulkan-driver), loaded through libadrenotools (BSD-2-Clause), which the
    // APK carries beside it with its hook libraries: a second copy of the system's loader in a linker namespace of its own, whose driver is this library. The loader keeps
    // making the surface and the swapchain, which Turnip on Android has none of (the platform loader makes them over VK_ANDROID_native_buffer). TOTKDroid, a port of Tears
    // of the Kingdom 1.4.3 that also replays NVN on Vulkan, measured its Great Sky Island forest at GPU 16-17 ms a frame on Turnip on an Adreno 830 (docs/FPS-2026-10-31.md),
    // against 22-27 ms here on Qualcomm's driver. A driver that does not load, or offers no Vulkan 1.3 GPU, leaves the system's
    const char *drv = getenv("DM_VK_DRIVER"); void *lib = NULL; extern const char *g_vk_custom_drv;
    // The player's own Turnip (the launcher's Configurações → Gráficos: an AdrenoTools .zip unpacked into the app's internal files/drivers/user/; front_android.cumul.c
    // driver_load sets DM_VK_DRIVER_USER and DM_VK_DRIVER_USER_DIR): tried first, through the same adrenotools with the APK's hooks; one that does not load or offers no
    // Vulkan 1.3 GPU leaves the APK's driver (DM_VK_DRIVER), then the system's. Its pipeline cache is its own (vk_cache_path: the driver's name, version and UUID)
    const char *udrv = getenv("DM_VK_DRIVER_USER"), *udir = getenv("DM_VK_DRIVER_USER_DIR");
    if (udrv && *udrv && udir && *udir) {
        Dl_info di; char dir[512] = "";
        if (dladdr((void *)vk_init, &di) && di.dli_fname && strrchr(di.dli_fname, '/')) snprintf(dir, sizeof dir, "%.*s", (int)(strrchr(di.dli_fname, '/') - di.dli_fname), di.dli_fname);
        void *at = dlopen("libadrenotools.so", RTLD_NOW | RTLD_LOCAL);
        void *(*open_vk)(int, int, const char *, const char *, const char *, const char *, const char *, void **) =
            at ? (void *(*)(int, int, const char *, const char *, const char *, const char *, const char *, void **))dlsym(at, "adrenotools_open_libvulkan") : NULL;
        if (!open_vk || !*dir) VKLOG("[RED] the player's driver %s: no libadrenotools in the APK; the APK's driver instead", udrv);
        else if (!(lib = open_vk(RTLD_NOW | RTLD_LOCAL, 1 /* ADRENOTOOLS_DRIVER_CUSTOM */, NULL, dir, udir, udrv, NULL, NULL)))
            VKLOG("[RED] the player's driver %s: adrenotools could not load it from %s; the APK's driver instead", udrv, udir);
        else if (!(p_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr")) || !drv_has_gpu(p_vkGetInstanceProcAddr)) {
            VKLOG("[RED] the player's driver %s: no Vulkan 1.3 GPU through it; the APK's driver instead", udrv); lib = NULL; }
        else { VKLOG("Vulkan driver %s, the player's own (%s), through adrenotools", udrv, udir); g_vk_custom_drv = udrv; drv = NULL; }
    }
    if (drv && *drv) {
        Dl_info di; char dir[512] = "", dirs[520] = "";   // the APK's extracted libraries (mkapk.py: extractNativeLibs), where adrenotools finds its hooks and the driver
        if (dladdr((void *)vk_init, &di) && di.dli_fname && strrchr(di.dli_fname, '/')) {
            snprintf(dir, sizeof dir, "%.*s", (int)(strrchr(di.dli_fname, '/') - di.dli_fname), di.dli_fname); snprintf(dirs, sizeof dirs, "%s/", dir); }
        void *at = dlopen("libadrenotools.so", RTLD_NOW | RTLD_LOCAL);
        void *(*open_vk)(int, int, const char *, const char *, const char *, const char *, const char *, void **) =
            at ? (void *(*)(int, int, const char *, const char *, const char *, const char *, const char *, void **))dlsym(at, "adrenotools_open_libvulkan") : NULL;
        if (!open_vk || !*dir) VKLOG("[RED] DM_VK_DRIVER %s: no libadrenotools in the APK (%s); the system's driver instead", drv, at ? "no adrenotools_open_libvulkan" : dlerror());
        else if (!(lib = open_vk(RTLD_NOW | RTLD_LOCAL, 1 /* ADRENOTOOLS_DRIVER_CUSTOM */, NULL, dir, dirs, drv, NULL, NULL)))
            VKLOG("[RED] DM_VK_DRIVER %s: adrenotools could not load it from %s; the system's driver instead", drv, dir);
        else if (!(p_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr")) || !drv_has_gpu(p_vkGetInstanceProcAddr)) {
            VKLOG("[RED] DM_VK_DRIVER %s: no Vulkan 1.3 GPU through it; the system's driver instead", drv); lib = NULL; }   // (left loaded: a driver does not always unload cleanly)
        else { VKLOG("Vulkan driver %s through adrenotools, not the system's (%s)", drv, dir); g_vk_custom_drv = drv; }
    }
    if (!lib) {
        if (!(lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL))) die("[vk] libvulkan.so: %s", dlerror());
        p_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    }
    vkCreateInstance = (PFN_vkCreateInstance)p_vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    const char *iext[] = {"VK_KHR_surface", "VK_KHR_android_surface", "VK_EXT_debug_utils"};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dmhost", 1, "nxnative", 1, VK_API_VERSION_1_3};
    // DM_VK_VALIDATE=1: Khronos's validation layer, which the APK carries only when built with it (mkapk.py --extra-so); its messages go to the log
    int validate = getenv("DM_VK_VALIDATE") && atoi(getenv("DM_VK_VALIDATE"));
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, validate ? 1u : 0u, layers, validate ? 3u : 2u, iext};
    VkResult ir = vkCreateInstance(&ici, NULL, &V.inst);
    if (ir && validate) { VKLOG("[RED] validation layer not available (%d): running without it", ir); validate = 0; ici.enabledLayerCount = 0; ici.enabledExtensionCount = 2; ir = vkCreateInstance(&ici, NULL, &V.inst); }
    VKCHK(ir);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT mk = (PFN_vkCreateDebugUtilsMessengerEXT)p_vkGetInstanceProcAddr(V.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, NULL, 0,
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, vk_validation_msg, NULL};
        VkDebugUtilsMessengerEXT m; if (mk && !mk(V.inst, &mi, NULL, &m)) VKLOG("validation layer on");
    }
#define VK_LOADI(f) f = (PFN_##f)p_vkGetInstanceProcAddr(V.inst, #f);
    VK_FNS(VK_LOADI)
    uint32_t n = 1; VKCHK(vkEnumeratePhysicalDevices(V.inst, &n, &V.pd)); if (!n) die("[vk] no GPU");
    vkGetPhysicalDeviceProperties(V.pd, &V.props); vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mem);
    // the device names itself before any check below can stop: a Moto g 5G 2024's log (Adreno 619) ended at the timeline check with no GPU or driver named.
    // driver: as Qualcomm encodes it (VK_MAKE_VERSION: 512.530.0), with the raw value for other vendors
    { uint32_t d = V.props.driverVersion;
      VKLOG("GPU %s (vendor %#x, device %#x), Vulkan %u.%u.%u, driver %u.%u.%u (%#x)", V.props.deviceName, V.props.vendorID, V.props.deviceID, VK_API_VERSION_MAJOR(V.props.apiVersion),
            VK_API_VERSION_MINOR(V.props.apiVersion), VK_API_VERSION_PATCH(V.props.apiVersion), d >> 22, d >> 12 & 0x3ff, d & 0xfff, d); }
    uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, NULL);
    VkQueueFamilyProperties qp[16]; if (qn > 16) qn = 16; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, qp);
    V.qf = 0; while (V.qf < qn && (qp[V.qf].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) V.qf++;
    if (V.qf == qn) die("[vk] no graphics + compute queue");
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(V.pd, NULL, &ne, NULL);
    VkExtensionProperties *ex = calloc(ne, sizeof *ex); vkEnumerateDeviceExtensionProperties(V.pd, NULL, &ne, ex);
    const char *want[] = {"VK_KHR_swapchain", "VK_ANDROID_external_memory_android_hardware_buffer", "VK_EXT_queue_family_foreign", "VK_EXT_custom_border_color",
                          "VK_EXT_robustness2", "VK_EXT_depth_clip_control", "VK_EXT_provoking_vertex", "VK_EXT_index_type_uint8", "VK_EXT_transform_feedback",
                          "VK_GOOGLE_display_timing"};
    const char *on[64]; uint32_t non = 0;
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) if (has_ext(ex, ne, want[i])) on[non++] = want[i]; else VKLOG("device has no %s", want[i]);
    // A Vulkan 1.1 or 1.2 device (Legion Y700 2023, Adreno 730: its stock driver reports 1.1) has what the replay uses from 1.2 / 1.3 as extensions: they are enabled
    // when present, so the features chained below and the functions loaded by their KHR names are valid there. A 1.3 device needs none of them
    int v12 = V.props.apiVersion >= VK_API_VERSION_1_2, v13 = V.props.apiVersion >= VK_API_VERSION_1_3; uint32_t npromo = 0;
    static const char *promo12[] = {"VK_KHR_create_renderpass2", "VK_KHR_imageless_framebuffer", "VK_KHR_image_format_list", "VK_KHR_depth_stencil_resolve", "VK_KHR_timeline_semaphore",
        "VK_KHR_shader_float16_int8", "VK_KHR_8bit_storage", "VK_EXT_descriptor_indexing", "VK_EXT_scalar_block_layout", "VK_KHR_uniform_buffer_standard_layout",
        "VK_KHR_shader_float_controls", "VK_KHR_spirv_1_4", "VK_KHR_vulkan_memory_model", "VK_KHR_separate_depth_stencil_layouts", "VK_EXT_host_query_reset",
        "VK_KHR_sampler_mirror_clamp_to_edge", "VK_KHR_draw_indirect_count", "VK_KHR_buffer_device_address", "VK_EXT_shader_viewport_index_layer", "VK_EXT_sampler_filter_minmax",
        "VK_KHR_shader_subgroup_extended_types", "VK_KHR_shader_atomic_int64", "VK_KHR_driver_properties"};
    static const char *promo13[] = {"VK_EXT_image_robustness", "VK_KHR_dynamic_rendering", "VK_KHR_synchronization2", "VK_EXT_shader_demote_to_helper_invocation",
        "VK_EXT_subgroup_size_control", "VK_KHR_copy_commands2", "VK_KHR_maintenance4", "VK_KHR_format_feature_flags2", "VK_EXT_extended_dynamic_state",
        "VK_KHR_zero_initialize_workgroup_memory", "VK_KHR_shader_terminate_invocation", "VK_EXT_inline_uniform_block", "VK_EXT_pipeline_creation_cache_control",
        "VK_EXT_texel_buffer_alignment", "VK_EXT_4444_formats", "VK_KHR_shader_integer_dot_product", "VK_EXT_private_data"};
    for (unsigned i = 0; !v12 && i < sizeof promo12 / sizeof *promo12 && non < 64; i++) if (has_ext(ex, ne, promo12[i])) { on[non++] = promo12[i]; npromo++; }
    for (unsigned i = 0; !v13 && i < sizeof promo13 / sizeof *promo13 && non < 64; i++) if (has_ext(ex, ne, promo13[i])) { on[non++] = promo13[i]; npromo++; }
    // features: what the replay uses when the device has it. VkPhysicalDeviceVulkan11/12/13Features are valid only on a 1.2 / 1.3 device (a 1.1 driver ignores
    // them and nothing would be enabled); below that, the same features come through Vulkan 1.1's own structs and those of the extensions enabled above (xf)
    static const struct { const char *ext; VkStructureType s; } XF[] = {   // ext NULL: Vulkan 1.1 core, VkPhysicalDeviceVulkan11Features's members
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES},
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES},
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES},
        {"VK_KHR_imageless_framebuffer", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES}, {"VK_KHR_timeline_semaphore", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES},
        {"VK_KHR_shader_float16_int8", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES}, {"VK_KHR_8bit_storage", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES},
        {"VK_EXT_descriptor_indexing", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES}, {"VK_EXT_scalar_block_layout", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES},
        {"VK_KHR_uniform_buffer_standard_layout", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES}, {"VK_KHR_vulkan_memory_model", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES},
        {"VK_KHR_separate_depth_stencil_layouts", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES}, {"VK_EXT_host_query_reset", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES},
        {"VK_KHR_buffer_device_address", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES}, {"VK_KHR_shader_subgroup_extended_types", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES},
        {"VK_KHR_shader_atomic_int64", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES},   // (mirror clamp, indirect count, minmax, viewport layer: the extension is the feature)
        {"VK_KHR_dynamic_rendering", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES}, {"VK_KHR_synchronization2", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES},
        {"VK_EXT_shader_demote_to_helper_invocation", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES}, {"VK_EXT_subgroup_size_control", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES},
        {"VK_KHR_maintenance4", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES}, {"VK_KHR_zero_initialize_workgroup_memory", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES},
        {"VK_KHR_shader_terminate_invocation", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES}, {"VK_EXT_inline_uniform_block", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES},
        {"VK_EXT_pipeline_creation_cache_control", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES}, {"VK_KHR_shader_integer_dot_product", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES},
        {"VK_EXT_private_data", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES}};   // (VK_EXT_image_robustness: robustImageAccess stays off, as on 1.3)
    uint32_t nxf = sizeof XF / sizeof *XF; featx_t xf[sizeof XF / sizeof *XF]; memset(xf, 0, sizeof xf); VkBaseOutStructure *xs = NULL;
    for (int i = (int)nxf - 1; i >= 0; i--) if (XF[i].ext ? is_on(on, non, XF[i].ext) : !v12) { xf[i].h.sType = XF[i].s; xf[i].h.pNext = xs; xs = &xf[i].h; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, xs};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, v13 ? (void *)&f13 : xs};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 ff = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, v12 ? (void *)&f11 : xs};
    vkGetPhysicalDeviceFeatures2(V.pd, &ff);
    // without timeline semaphores (Vulkan 1.1 drivers: the Adreno 618 / 619 of 2021, 512.530) each submission signals a fence of a ring instead (slots_init).
    // DM_VK_X_FENCES=1 (start-up): the fences on a device that has them; with DM_VK_X_BC_CPU=1 below, a device of today stands in for those drivers
    { const char *e = getenv("DM_VK_X_FENCES");
      V.has_timeline = (v12 ? f12.timelineSemaphore : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)[0]) && !(e && atoi(e)); }
    if (!V.has_timeline) VKLOG("no timeline semaphores (Vulkan 1.2 or VK_KHR_timeline_semaphore): submissions signal fences");
    // dynamic rendering is 1.3 or its extension with the feature on; a loaded pointer does not tell, since the loader hands out a trampoline for core functions the driver lacks
    V.has_dynrender = v13 ? f13.dynamicRendering : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES)[0];
    // imageless framebuffers need render pass 2 (gfx_vk_exec.c rp_get): core in 1.2, else its extension
    V.has_imageless = v12 ? f12.imagelessFramebuffer : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES)[0] && is_on(on, non, "VK_KHR_create_renderpass2");
    V.has_indirect_count = v12 ? f12.drawIndirectCount : is_on(on, non, "VK_KHR_draw_indirect_count");
    V.has_multi_draw = ff.features.multiDrawIndirect;
    if (!V.has_imageless && !V.has_dynrender) die("[vk] the device has neither dynamic rendering nor imageless framebuffers with render pass 2: passes cannot be begun");
    if (!v13) VKLOG("Vulkan %u.%u device: %u extensions enabled for the features promoted to 1.2 / 1.3; dynamic rendering %s", VK_API_VERSION_MAJOR(V.props.apiVersion),
                    VK_API_VERSION_MINOR(V.props.apiVersion), npromo, V.has_dynrender ? "yes" : "no (render pass objects only)");
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fcb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesEXT fr2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &fcb};
    VkPhysicalDeviceDepthClipControlFeaturesEXT fdc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, &fr2};
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT fu8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT, &fdc};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT fxf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, &fu8};
    VkPhysicalDeviceFeatures2 fx = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fxf};
    vkGetPhysicalDeviceFeatures2(V.pd, &fx);
    // transform feedback (NVN BeginTransformFeedback; gfx_vk_exec.c xfb_*): Xenoblade Chronicles 3 captures particle state with it
    V.has_xfb = fxf.transformFeedback && has_ext(ex, ne, "VK_EXT_transform_feedback"); fxf.geometryStreams = 0;
    fr2.robustBufferAccess2 = 0; fr2.robustImageAccess2 = 0;   // nullDescriptor only: unbound slots read 0 without a dummy
    V.has_custom_border = fcb.customBorderColors && has_ext(ex, ne, "VK_EXT_custom_border_color");
    V.has_robust2 = fr2.nullDescriptor && has_ext(ex, ne, "VK_EXT_robustness2");
    V.has_depth_clip_ctl = fdc.depthClipControl && has_ext(ex, ne, "VK_EXT_depth_clip_control");
    V.has_dtiming = has_ext(ex, ne, "VK_GOOGLE_display_timing");   // frame pacing on the display (gfx_vk_present.c pace_*)
    V.has_bc = ff.features.textureCompressionBC; V.has_astc = ff.features.textureCompressionASTC_LDR; V.has_gs = ff.features.geometryShader;
    { const char *e = getenv("DM_VK_X_BC_CPU"); if (e && atoi(e)) V.has_bc = 0; }   // (start-up) BC textures decoded on the CPU as on a device without them (gfx_vk_tex.c bc_decode)
    V.max_aniso = V.props.limits.maxSamplerAnisotropy;
    // subgroups: where the shaders' votes, ballots and shuffles may run; a module whose stage lacks them runs as subgroups of one invocation (gfx_vk_shader.c, spv_one_lane).
    // Turnip lists graphics stages and quad operations only on a GPU with getfiberid (tu_device.cc): the Adreno 7xx have it, the Adreno 650 (a6xx gen3) not (compute alone).
    // DM_VK_SUBGROUP_PIN=<lanes> (start-up): game pipelines' fragment and compute stages run at that subgroup size (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo)
    // where requiredSubgroupSizeStages allows it; by default the driver picks per pipeline (Turnip on Adreno 6xx / 7xx: 64 or 128, only those two stages pinnable)
    { VkPhysicalDeviceSubgroupSizeControlProperties sc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
      VkPhysicalDeviceSubgroupProperties sg = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, v13 || has_ext(ex, ne, "VK_EXT_subgroup_size_control") ? (void *)&sc : NULL};
      VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sg}; vkGetPhysicalDeviceProperties2(V.pd, &p2);
      int ctl = v13 ? f13.subgroupSizeControl : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES)[0];   // (enabled below with the rest of the chain)
      V.sg_size = sg.subgroupSize; V.sg_stages = sg.supportedStages; V.sg_ops = sg.supportedOperations; V.sg_quad_all = sg.quadOperationsInAllStages;
      V.sg_min = sc.minSubgroupSize ? sc.minSubgroupSize : sg.subgroupSize; V.sg_max = sc.maxSubgroupSize ? sc.maxSubgroupSize : sg.subgroupSize; V.sg_maxwgs = sc.maxComputeWorkgroupSubgroups;
      uint32_t pinnable = ctl ? sc.requiredSubgroupSizeStages : 0, st = pinnable & (VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT);
      VKLOG("subgroups: size %u (%u-%u), stages %#x, ops %#x, quad all stages %s, pinnable %#x", V.sg_size, V.sg_min, V.sg_max, V.sg_stages, V.sg_ops, V.sg_quad_all ? "yes" : "no", pinnable);
      const char *e = getenv("DM_VK_SUBGROUP_PIN"); uint32_t pin = e ? (uint32_t)atoi(e) : 0;
      if (pin && (!st || (pin & (pin - 1)) || pin < V.sg_min || pin > V.sg_max)) VKLOG("[RED] DM_VK_SUBGROUP_PIN=%u: the device cannot pin fragment or compute shaders to it (sizes %u-%u, pinnable stages %#x): the driver picks", pin, V.sg_min, V.sg_max, pinnable);
      else if (pin) { V.sg_pin_stages = st; V.sg_pin = (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, pin};
                      VKLOG("subgroups: stages %#x pinned to %u lanes (DM_VK_SUBGROUP_PIN)", st, pin); } }
    // enable: everything the shaders may use that the device has
    VkPhysicalDeviceFeatures en = ff.features; en.robustBufferAccess = 0; en.shaderFloat64 = 0;
    { extern int g_occ_precise; g_occ_precise = ff.features.occlusionQueryPrecise; }   // (enabled with the rest: vk_occ_begin)
    f12.bufferDeviceAddressCaptureReplay = 0; f12.bufferDeviceAddressMultiDevice = 0;
    featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)[1] = featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)[2] = 0;   // (its extension's: the same two)
    f13.robustImageAccess = 0;
    fcb.pNext = NULL; fr2.pNext = V.has_custom_border ? (void *)&fcb : NULL; fdc.pNext = V.has_robust2 ? (void *)&fr2 : (V.has_custom_border ? (void *)&fcb : NULL);
    fu8.pNext = V.has_depth_clip_ctl ? (void *)&fdc : fdc.pNext;
    fxf.pNext = &fu8;
    VkBaseOutStructure *t = ff.pNext; while (t->pNext) t = t->pNext;   // the queried chain (core / promoted features), then the extensions'
    t->pNext = V.has_xfb ? (VkBaseOutStructure *)&fxf : (VkBaseOutStructure *)&fu8;
    VkPhysicalDeviceFeatures2 enf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, ff.pNext, en};
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, V.qf, 1, &prio};
    // DM_VK_CAPTURE_IR=<vs key>[,<vs key>...] (start-up, debugging): pipelines with these vertex shaders keep the driver's internal representations (NIR, the GPU's
    // assembly), written to DM_ROOT/ir_<vs>_<fs>.txt (gfx_vk_exec.cumul.c): what the driver made of two shaders that must compute the same position
    static VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, NULL, VK_TRUE};
    // DM_VK_SHADER_STATS=1 (start-up, a diagnosis session): every pipeline's driver statistics (gfx_vk_exec.cumul.c sstats_write) need the same extension
    { extern int g_vk_capture_ir, g_vk_sstats; const char *ce = getenv("DM_VK_CAPTURE_IR"), *ss = getenv("DM_VK_SHADER_STATS"); int ir = ce && *ce, st = ss && atoi(ss) > 0;
      if ((ir || st) && has_ext(ex, ne, "VK_KHR_pipeline_executable_properties") && non < 64) { on[non++] = "VK_KHR_pipeline_executable_properties"; pef.pNext = enf.pNext; enf.pNext = &pef; g_vk_capture_ir = 1; g_vk_sstats = st;
          if (ir) VKLOG("pipeline internal representations captured for vertex shaders %s", ce);
          if (st) VKLOG("pipeline statistics: every pipeline made without the pipeline cache, its driver statistics in DM_ROOT/shader_stats.tsv (DM_VK_SHADER_STATS)"); }
      else if (ir || st) VKLOG("[RED] DM_VK_CAPTURE_IR / DM_VK_SHADER_STATS: the device has no VK_KHR_pipeline_executable_properties"); }
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &enf, 0, 1, &qci, 0, NULL, non, on, NULL};
    VKCHK(vkCreateDevice(V.pd, &dci, NULL, &V.dev));
    vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)p_vkGetInstanceProcAddr(V.inst, "vkGetDeviceProcAddr");
#define VK_LOADD(f) f = (PFN_##f)vkGetDeviceProcAddr(V.dev, #f); if (!f) f = (PFN_##f)vkGetDeviceProcAddr(V.dev, #f "KHR"); if (!f) f = (PFN_##f)p_vkGetInstanceProcAddr(V.inst, #f);   // a promoted function by its extension's name (Vulkan 1.1 / 1.2 devices)
    VK_DEV_FNS(VK_LOADD)
    bd_install();
    const char *drs = getenv("DM_DYNRES"), *reuse = getenv("DM_VK_SCENE_MEMORY");
    if (drs && atof(drs) > 0 && !(reuse && !atoi(reuse)))
        scene_requirements = (PFN_vkGetImageMemoryRequirements2)vkGetDeviceProcAddr(V.dev, "vkGetImageMemoryRequirements2");
    extern PFN_vkGetBufferDeviceAddress vk_rise_pool_address;
    const char *paged_pools = getenv("DM_RISE_PAGED_POOLS");
    if (paged_pools && !strcmp(paged_pools,"1") && v12 && f12.bufferDeviceAddress && en.shaderInt64)
        vk_rise_pool_address = (PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(V.dev,"vkGetBufferDeviceAddress");
    // A driver can report the timeline-semaphore feature (and Vulkan 1.3) and still export no vkWaitSemaphores: the emulator's ranchu / gfxstream driver does
    // (both the device and the instance dispatcher return null for it and for vkGetSemaphoreCounterValue), and the first wait then called address 0
    // (SIGSEGV pc=0, lr=wait_fence+0x70, thread 'dm-vk-complete', South Park: The Stick of Truth). The feature query is not proof the entry points load:
    // without them the fence ring is used for both the submit and the wait, which V.has_timeline decides.
    if (V.has_timeline && (!vkWaitSemaphores || !vkGetSemaphoreCounterValue)) {
        VKLOG("[vk] timeline semaphores reported but vkWaitSemaphores / vkGetSemaphoreCounterValue did not load: submissions signal fences");
        V.has_timeline = 0;
    }
    { void vk_dq_init(void); vk_dq_init(); }   // DM_VK_MT_REPLAY: the vkCmd* calls through the recorder thread (gfx_vk_dq.c)
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    char path[1024]; const char *root = getenv("DM_ROOT"); void *data = NULL; size_t dn = 0;
    if (root && !getenv("DM_VK_NOPCACHE")) { pcache_path(path, sizeof path, root); FILE *f = fopen(path, "rb");   // DM_VK_NOPCACHE=1: start empty
        if (f) { fseek(f, 0, SEEK_END); dn = (size_t)ftell(f); fseek(f, 0, SEEK_SET); data = malloc(dn); if (fread(data, 1, dn, f) != dn) dn = 0; fclose(f); } }
    pci.initialDataSize = dn; pci.pInitialData = data;
    if (vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache)) { pci.initialDataSize = 0; pci.pInitialData = NULL; VKCHK(vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache)); }
    free(data); free(ex);
    VKLOG("%s, Vulkan %u.%u, driver %#x; timeline semaphores %s, BC %s, ASTC %s, geometry shaders %s, nullDescriptor %s, custom border colours %s, depth clip control %s, transform feedback %s; pipeline cache %zu bytes",
          V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion), VK_API_VERSION_MINOR(V.props.apiVersion), V.props.driverVersion, V.has_timeline ? "yes" : "no (fences)",
          V.has_bc ? "yes" : "no (decoded on the CPU)", V.has_astc ? "yes" : "no", V.has_gs ? "yes" : "no", V.has_robust2 ? "yes" : "no", V.has_custom_border ? "yes" : "no", V.has_depth_clip_ctl ? "yes" : "no", V.has_xfb ? "yes" : "no", dn);
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) VKLOG("memory type %u: heap %u, flags %#x%s%s%s", i, V.mem.memoryTypes[i].heapIndex, V.mem.memoryTypes[i].propertyFlags,
        V.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " visible" : "", V.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " coherent" : "",
        V.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " cached" : "");
    if (mem_diag_on()) VKLOG("[memdiag] enabled storage-image features: extended-formats %s, read-without-format %s, write-without-format %s",
        en.shaderStorageImageExtendedFormats ? "yes" : "no", en.shaderStorageImageReadWithoutFormat ? "yes" : "no", en.shaderStorageImageWriteWithoutFormat ? "yes" : "no");
    slots_init();
    completion_start();
    { void crash_handlers_check(const char *when); crash_handlers_check("after the Vulkan device was made"); }   // (again at present 600, gfx_vk_present.c: the shader compiler loads with the first pipelines)
}
const void *vk_sg_pin(VkShaderStageFlagBits stage, const uint32_t *local) {
    if (!(V.sg_pin_stages & stage)) return NULL;
    // a compute workgroup must fit in maxComputeWorkgroupSubgroups subgroups of the pinned size (VUID-VkPipelineShaderStageCreateInfo-pNext-02756): a larger one keeps the driver's size
    if (local && (uint64_t)local[0] * local[1] * local[2] > (uint64_t)V.sg_pin.requiredSubgroupSize * V.sg_maxwgs) return NULL;
    return &V.sg_pin;
}
// The pipeline cache to its file, one save at a time (the lock is held through the copy and the write). The size counts as saved only once the whole cache is in the
// file: before, it was marked before the copy, so a cache that grew between the size query and the copy (VK_INCOMPLETE) or a failed write was lost, and the next
// save of the same size was skipped (a review, 2026-11-22; peanuts-native vka_pso.c retries an incomplete copy the same way)
void vk_pipeline_cache_save(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static size_t last; static int nfail;
    const char *root = getenv("DM_ROOT"); if (!root || !V.pcache) return;
    pthread_mutex_lock(&mu);
    size_t n = 0; if (vkGetPipelineCacheData(V.dev, V.pcache, &n, NULL) || !n || n == last) { pthread_mutex_unlock(&mu); return; }   // unchanged since the last save
    void *d = NULL; VkResult r = VK_INCOMPLETE;
    for (int tries = 0; tries < 4 && r == VK_INCOMPLETE; tries++) {   // grown since the size query: room for some growth, then ask the size again
        size_t cap = n + n / 8 + 4096; void *nd = realloc(d, cap); if (!nd) break; d = nd; n = cap; r = vkGetPipelineCacheData(V.dev, V.pcache, &n, d);
        if (r == VK_INCOMPLETE && (vkGetPipelineCacheData(V.dev, V.pcache, &n, NULL) || !n)) break; }
    char path[1024], tmp[1100]; pcache_path(path, sizeof path, root); snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int ok = 0;
    if (r == VK_SUCCESS && n) { FILE *f = fopen(tmp, "wb");
        if (f) { ok = fwrite(d, 1, n, f) == n; ok = fclose(f) == 0 && ok; ok = ok && rename(tmp, path) == 0; if (!ok) remove(tmp); } }
    if (ok) last = n;
    else if (nfail++ < 8) VKLOG("[RED] pipeline cache: not saved (%s, %zu bytes, result %d); the next save tries again", path, n, (int)r);
    free(d); pthread_mutex_unlock(&mu);
}

// ---------------- memory pools ----------------
// DARK SOULS: REMASTERED made more than 4,096 pools within 3 s of boot (FromSoftware's engine gives many resources a small pool of its own: 0x1000, 0x12000 bytes), which stopped it
// with "too many memory pools"; the index (g_pool_ord) is 16-bit, so up to 65,535
#define MAXPOOL 32768
static vkpool_t g_pool[MAXPOOL]; static int g_npool;
static pthread_rwlock_t g_pool_mu = PTHREAD_RWLOCK_INITIALIZER;
static uint32_t g_pool_gen;   // bumped under the write lock when a pool is added or removed: vk_pool_of's per-thread cache holds while it is unchanged
// g_pool's indices by lo, remade under the write lock whenever a pool is added or removed: vk_pool_of searches it. A linear scan of g_pool behind the per-thread
// cache was 18% of the profiler's samples of Super Mario Bros. Wonder's replay in its first level (a draw looks up more pools than the cache holds); with the
// search its world map's replay took 4.2 ms a frame instead of 4.6-4.9
static uint16_t g_pool_ord[MAXPOOL];
// The index kept in order one pool at a time (sorting it whole at every add is O(n log n) a pool, which thousands of pools made slow): pool k (just appended) goes in at its place
static void pool_ord_insert(int k) {
    int lo = 0, hi = k; uint64_t a = g_pool[k].lo;
    while (lo < hi) { int m = (lo + hi) / 2; if (g_pool[g_pool_ord[m]].lo <= a) lo = m + 1; else hi = m; }
    memmove(g_pool_ord + lo + 1, g_pool_ord + lo, (size_t)(k - lo) * sizeof *g_pool_ord); g_pool_ord[lo] = (uint16_t)k;
}
// pool i removed and the last pool (index g_npool, already decremented) moved into its place: i leaves the index and the moved pool's entry takes index i
static void pool_ord_remove(int i) {
    int n = g_npool + 1, w = 0;
    for (int r = 0; r < n; r++) { uint16_t v = g_pool_ord[r]; if (v == i) continue; g_pool_ord[w++] = v == g_npool ? (uint16_t)i : v; }
}
static int recv_fds(int sock, int *fds, int max) {
    char data[4096], ctl[CMSG_SPACE(sizeof(int) * 16)]; struct iovec iov = {data, sizeof data};
    struct msghdr m = {0}; m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = ctl; m.msg_controllen = sizeof ctl;
    if (recvmsg(sock, &m, 0) < 0) return -1;
    int n = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int) && n < max; i++) fds[n++] = ((int *)CMSG_DATA(c))[i];
    return n;
}
static const VkBufferUsageFlags POOL_USAGE0 = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
#define POOL_USAGE (POOL_USAGE0 | (V.has_xfb ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0))   // any pool range may be a transform feedback buffer
PFN_vkGetBufferDeviceAddress vk_rise_pool_address;
static VkResult pool_copied_alloc(vkpool_t *p, uint64_t size, int cached) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    if (vk_rise_pool_address && !p->sparse) bi.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VkBuffer b; VkResult r = vkCreateBuffer(V.dev, &bi, NULL, &b); if (r) return r;
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b, &req);
    uint32_t type = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        (cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT), 0);
    if (type == UINT32_MAX) { vkDestroyBuffer(V.dev, b, NULL); return VK_ERROR_FEATURE_NOT_PRESENT; }
    VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,NULL,VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        (bi.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? &flags : NULL, req.size, type};
    VkDeviceMemory m; r = vkAllocateMemory(V.dev, &ai, NULL, &m);
    if (r) { vkDestroyBuffer(V.dev, b, NULL); return r; }
    void *map; r = vkBindBufferMemory(V.dev, b, m, 0);
    if (!r) r = vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &map);
    if (r) { vkDestroyBuffer(V.dev, b, NULL); vkFreeMemory(V.dev, m, NULL); return r; }
    p->buf = b; p->mem = m; p->shadow = map;
    p->noncoherent = !(V.mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    mem_diag_pool(size, req.memoryTypeBits, type); return VK_SUCCESS;
}
static void pool_cache_sync(vkpool_t *p, int invalidate, uint64_t lo, uint64_t hi) {
    if (!p->noncoherent) return;
    // Each pool owns/maps its allocation; round cache ranges out to whole atoms.
    VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, p->mem, 0, VK_WHOLE_SIZE};
    uint64_t atom = V.props.limits.nonCoherentAtomSize, size = p->hi - p->lo;
    range.offset = lo - lo % atom;
    uint64_t pad = (atom - hi % atom) % atom;
    // Use the allocation's end at the pool tail; subtract before rounding to avoid overflow.
    if (hi < size && pad < size - hi) range.size = hi + pad - range.offset;
    int diag = mem_diag_on(); uint64_t t = diag ? mem_diag_ns() : 0;
    if (invalidate) { VKCHK(vkInvalidateMappedMemoryRanges(V.dev, 1, &range)); }
    else { VKCHK(vkFlushMappedMemoryRanges(V.dev, 1, &range)); }
    if (diag) mem_diag_note(invalidate ? 4 : 3, t, range.size == VK_WHOLE_SIZE ? p->hi - p->lo - range.offset : range.size);
}
// Zero copy: the pages of [mem, mem+size) become an AHardwareBuffer's, imported as a VkBuffer. 0 on success
static int pool_zero_copy(vkpool_t *p, uint8_t *mem, uint64_t size) {
    AHardwareBuffer_Desc d = {(uint32_t)size, 1, 1, AHARDWAREBUFFER_FORMAT_BLOB,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, 0, 0, 0};
    if (size > 0xffffffffull) { mem_diag_zc(0, "size", size, "limit", -1); return -1; }
    AHardwareBuffer *ahb; int ar = AHardwareBuffer_allocate(&d, &ahb);
    if (ar) { mem_diag_zc(1, "AHardwareBuffer_allocate", size, "return", ar); return -1; }
    int sv[2]; if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
        mem_diag_zc(2, "socketpair", size, "errno", errno); AHardwareBuffer_release(ahb); return -1; }
    int fds[16], nfd = -1;
    ar = AHardwareBuffer_sendHandleToUnixSocket(ahb, sv[0]);
    if (!ar) { nfd = recv_fds(sv[1], fds, 16); if (nfd < 1) mem_diag_zc(4, "recv_fds", size, "return", nfd); }
    else mem_diag_zc(3, "AHardwareBuffer_sendHandleToUnixSocket", size, "return", ar);
    close(sv[0]); close(sv[1]);
    if (nfd < 1) { AHardwareBuffer_release(ahb); return -1; }
    // copy the pool's current contents into the buffer through a temporary mapping, then put the buffer's pages at the pool's address
    uint8_t *tmp = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    int ok = tmp != MAP_FAILED;
    if (ok) {
        memcpy(tmp, mem, size); munmap(tmp, size);
        ok = mmap(mem, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fds[0], 0) == mem;
        if (!ok) mem_diag_zc(6, "mmap-fixed", size, "errno", errno);
    } else mem_diag_zc(5, "mmap-temporary", size, "errno", errno);
    for (int i = 0; i < nfd; i++) close(fds[i]);
    if (!ok) { AHardwareBuffer_release(ahb); return -1; }
    VkAndroidHardwareBufferPropertiesANDROID ap = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    if (vk_rise_pool_address) bi.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VkResult vr = vkGetAndroidHardwareBufferPropertiesANDROID(V.dev, ahb, &ap);
    if (vr) { mem_diag_zc(7, "vkGetAndroidHardwareBufferPropertiesANDROID", size, "VkResult", vr); AHardwareBuffer_release(ahb); return -2; }
    vr = vkCreateBuffer(V.dev, &bi, NULL, &p->buf);
    if (vr) { mem_diag_zc(8, "vkCreateBuffer", size, "VkResult", vr); AHardwareBuffer_release(ahb); return -2; }
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, p->buf};   // the driver requires a dedicated allocation for an imported AHardwareBuffer
    VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,&ded,VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkImportAndroidHardwareBufferInfoANDROID imp = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        vk_rise_pool_address ? (const void *)&flags : &ded, ahb};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, ap.allocationSize, vk_mem_type(ap.memoryTypeBits, 0, 0)};
    vr = vkAllocateMemory(V.dev, &ai, NULL, &p->mem);
    if (!vr) { vr = vkBindBufferMemory(V.dev, p->buf, p->mem, 0); if (vr) mem_diag_zc(10, "vkBindBufferMemory", size, "VkResult", vr); }
    else mem_diag_zc(9, "vkAllocateMemory", size, "VkResult", vr);
    if (vr) { vkDestroyBuffer(V.dev, p->buf, NULL); AHardwareBuffer_release(ahb); return -2; }
    p->ahb = ahb; p->zero_copy = 1;
    return 0;
}
// A zero-copy pool's dma-buf mapped again over [mem, mem+len) in one piece per chunk, read-only (nvn_dirty_defrag: the mappings its protection split never merge). 0 = done
int vk_pool_remap_ro(void *mem, size_t len) {
    int rc = 0; uint64_t done = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool && !rc; i++) {
        vkpool_t *p = &g_pool[i]; if (p->base != (uint64_t)(uintptr_t)mem || p->end - p->base != len) continue;
        if (!p->zero_copy) { if (!p->shadow) { rc = -1; break; } done += p->hi - p->lo; continue; }   // a copied pool: nothing to map again (its protection stays as it is), and done, so defrag stops taking its pages busy
        int sv[2], fds[16], nfd = -1; if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) { rc = -1; break; }
        if (!AHardwareBuffer_sendHandleToUnixSocket(p->ahb, sv[0])) nfd = recv_fds(sv[1], fds, 16);
        close(sv[0]); close(sv[1]);
        void *at = (void *)(uintptr_t)p->lo; rc = nfd >= 1 && mmap(at, p->hi - p->lo, PROT_READ, MAP_SHARED | MAP_FIXED, fds[0], 0) == at ? 0 : -1;
        for (int k = 0; k < nfd; k++) close(fds[k]);
        if (!rc) done += p->hi - p->lo;
    }
    pthread_rwlock_unlock(&g_pool_mu);
    return !rc && done == len ? 0 : -1;
}
static void pool_copy_back(vkpool_t *p) {   // the pages go back to anonymous memory with the buffer's contents (the game may reuse the memory)
    uint64_t size = p->hi - p->lo; uint8_t *mem = (uint8_t *)(uintptr_t)p->lo;
    uint8_t *save = malloc(size); if (save) memcpy(save, mem, size);
    mmap(mem, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (save) { memcpy(mem, save, size); free(save); }
}
// Pools over ZC_CHUNK are made of chunks of at most that size, each a pool entry with an AHardwareBuffer of its own: the Adreno 830's gralloc allocator service
// (vendor.qti.hardware.display.allocator-service, snapalloc) aborts on a BLOB of 812 MB ("ubsan: mul-overflow" in SnapConstraintManager::AlignmentToAlignedConstraints),
// and the whole Android UI restarts with it; 400 MB ones work (13 Sentinels: Aegis Rim's 0x32c00000-byte pool). A range across two chunks has no buffer (vk_pool_of)
#define ZC_CHUNK 0x10000000ull
static void pool_add_one(const void *mem, uint64_t size, uint64_t base, uint64_t end);
// DM_VK_ZEROCOPY_MAX_MB=<n>: pools bigger than n MB are copied, not zero-copy, and kept whole (a copied pool takes no hardware buffer, so no chunks). The Legion Y700
// 2023's gralloc aborts the process (no error returned) allocating a hardware buffer for Unicorn Overlord's 860 MB pool, while its pools up to 250 MB are fine
static int zc_over(uint64_t size) { static uint64_t m = 1; if (m == 1) { const char *e = getenv("DM_VK_ZEROCOPY_MAX_MB"); m = e && atoi(e) > 0 ? (uint64_t)atoi(e) << 20 : 0; } return m && size > m; }
void mtl_pool_add(const void *mem, uint64_t size) {
    vk_init();
    if (!size) return;
    uint64_t a = (uint64_t)(uintptr_t)mem, c = ((a | size) & 0xfff) || zc_over(size) ? size : ZC_CHUNK;
    for (uint64_t o = 0; o < size; o += c) pool_add_one((const uint8_t *)mem + o, size - o < c ? size - o : c, a, a + size);
    if (size > c) VKLOG("memory pool %p +%#llx: %llu chunks of at most %#llx", mem, (unsigned long long)size, (unsigned long long)((size + c - 1) / c), c);
}
static void pool_add_one(const void *mem, uint64_t size, uint64_t base, uint64_t end) {
    pthread_rwlock_wrlock(&g_pool_mu);
    if (g_npool == MAXPOOL) { pthread_rwlock_unlock(&g_pool_mu); die("[vk] too many memory pools"); }
    vkpool_t *p = &g_pool[g_npool]; memset(p, 0, sizeof *p);
    p->lo = (uint64_t)(uintptr_t)mem; p->hi = p->lo + size; p->base = base; p->end = end; { static uint64_t ser; p->serial = ++ser; }
    int zc = ((uintptr_t)mem & 0xfff) || (size & 0xfff) ? -3 : getenv("DM_VK_NO_ZEROCOPY") ? -4 : zc_over(end - base) ? -5 : pool_zero_copy(p, (uint8_t *)mem, size);
    if (zc) {
        static int said; if (!said++) VKLOG("[RED] memory pool %p +%#llx could not be zero-copy (%d): a GPU copy is refreshed before each submission (slow)", mem, (unsigned long long)size, zc);
        const char *e = getenv("DM_VK_POOL_CACHED"); int cached = e && atoi(e);
        VkResult r = VK_ERROR_FEATURE_NOT_PRESENT;
        if (cached && vkFlushMappedMemoryRanges && vkInvalidateMappedMemoryRanges) r = pool_copied_alloc(p, size, 1);
        if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
        if (r) {
            if (cached && mem_diag_on()) VKLOG("[memdiag] cached pool unavailable (%d), using coherent memory", r);
            VKCHK(pool_copied_alloc(p, size, 0));
        }
    }
    pool_ord_insert(g_npool++); __atomic_fetch_add(&g_pool_gen, 1, __ATOMIC_RELEASE);
    int np = g_npool;
    pthread_rwlock_unlock(&g_pool_mu);
    if (np >= 1024 && !(np & (np - 1))) VKLOG("%d memory pools live", np);
    static uint64_t zc_bytes, cp_bytes; if (zc) cp_bytes += size; else zc_bytes += size;
    static int nlog; if (nlog++ < 24) VKLOG("memory pool %p +%#llx: %s (zero-copy %.1f MB, copied %.1f MB)", mem, (unsigned long long)size, zc ? "copied" : "zero-copy", zc_bytes / 1048576.0, cp_bytes / 1048576.0);
}
void mtl_pool_del(const void *mem) {
    for (;;) {   // every chunk of the pool
        pthread_rwlock_wrlock(&g_pool_mu);
        int i = 0; while (i < g_npool && g_pool[i].base != (uint64_t)(uintptr_t)mem) i++;
        if (i == g_npool) { pthread_rwlock_unlock(&g_pool_mu); return; }
        vkpool_t p = g_pool[i]; g_pool[i] = g_pool[--g_npool]; pool_ord_remove(i); __atomic_fetch_add(&g_pool_gen, 1, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&g_pool_mu);
        if (p.zero_copy) pool_copy_back(&p);
        if (p.sparse && p.buf && !p.mem) { void ts_reg_drop(uint64_t); ts_reg_drop(p.serial); }
        free(p.baseline);
        vk_defer_free_buffer(p.buf, p.mem);   // the AHardwareBuffer goes with the imported memory's last reference
        if (p.ahb) AHardwareBuffer_release(p.ahb);
    }
}
void vk_sparse_pool_add(const void *mem, uint64_t size) {
    vk_init();
    pthread_rwlock_wrlock(&g_pool_mu);
    if (g_npool == MAXPOOL) die("[vk] too many sparse memory pools");
    vkpool_t *p = &g_pool[g_npool]; memset(p, 0, sizeof *p);
    p->lo = p->base = (uint64_t)(uintptr_t)mem; p->hi = p->end = p->lo + size; p->sparse = 1;
    static uint64_t serial = 1ull << 63; p->serial = ++serial;
    pool_ord_insert(g_npool++); __atomic_fetch_add(&g_pool_gen, 1, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&g_pool_mu);
}
// The replay thread (the first to prepare a draw: gfx_vk_exec.c prepare_draw) keeps its per-thread caches in plain statics: in a library loaded with dlopen every
// __thread access went through the dynamic TLS resolver (tlsdesc_resolver_dynamic, ~1.7% of Rise's replay thread). Other threads keep their __thread copies
// Which thread: by its thread pointer (tpidr_el0, one instruction) on arm64. pthread_self() and pthread_equal() were two libc calls through the PLT at every
// vk_pool_of / vk_ubd_overlaps, tens of thousands a frame: ~2.5% of Rise's replay thread in the heavy village (2026-11-14). The replay thread lives as long as the process
static pthread_t g_rep_thr; static int g_rep_set; static uint64_t g_rep_tp;
static inline uint64_t thr_ptr(void) {
#if defined(__aarch64__)
    uint64_t t; __asm__("mrs %0, tpidr_el0" : "=r"(t)); return t;
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}
void vk_replay_thread_mark(void) { if (!__atomic_load_n(&g_rep_set, __ATOMIC_ACQUIRE)) { g_rep_thr = pthread_self(); g_rep_tp = thr_ptr(); __atomic_store_n(&g_rep_set, 1, __ATOMIC_RELEASE); } }
static inline int on_replay_thread(void) { return __atomic_load_n(&g_rep_set, __ATOMIC_ACQUIRE) && thr_ptr() == g_rep_tp; }
int vk_on_replay_thread(void) { return on_replay_thread(); }   // (gfx_vk_tex.c img_drop_idle)
// The pools this thread found, while none was added or removed, direct-mapped by the address's MB (PCACHE slots): the replay looks up every buffer binding of
// every draw. The 4-entry list before missed in Rise's heavy village views (2,400 draws a frame): vk_pool_of 10.6% of the replay thread there and the read lock
// another 4.2% (2026-11-14). The thread-local copy is reached through a function of its own: taking its address beside the static one made every call, on the
// replay thread too, go through the dynamic TLS resolver (tlsdesc_resolver_dynamic, 2.4% of the replay thread)
enum { PCACHE = 256 };
typedef struct { uint32_t gen; vkpool_t *p[PCACHE]; } pool_cache_t;   // gen: g_pool_gen + 1 (0: empty)
static __attribute__((noinline)) pool_cache_t *pool_cache_tls(void) { static __thread pool_cache_t tc; return &tc; }
vkpool_t *vk_pool_of(uint64_t addr, uint64_t len) {
    if (len > UINT64_MAX - addr) return NULL;
    static pool_cache_t rc;
    pool_cache_t *cp; if (on_replay_thread()) cp = &rc; else cp = pool_cache_tls();
    uint32_t g = __atomic_load_n(&g_pool_gen, __ATOMIC_ACQUIRE) + 1; unsigned slot = (unsigned)(addr >> 20) % PCACHE;
    if (cp->gen == g) { vkpool_t *p = cp->p[slot]; if (p && addr >= p->lo && addr + len <= p->hi) return p; }
    vkpool_t *r = NULL; int across = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    int lo = 0, hi = g_npool;   // the last pool by lo that starts at or below addr
    while (lo < hi) { int m = (lo + hi) / 2; if (g_pool[g_pool_ord[m]].lo <= addr) lo = m + 1; else hi = m; }
    if (lo > 0) { vkpool_t *p = &g_pool[g_pool_ord[lo - 1]]; if (addr + len <= p->hi) r = p; }
    if (!r)   // not in that one: the scan as before (pools over the same memory, and the range across two chunks it reports)
        for (int i = 0; i < g_npool; i++) if (addr >= g_pool[i].lo && addr + len <= g_pool[i].hi) { r = &g_pool[i]; break; }
                                           else if (addr >= g_pool[i].lo && addr < g_pool[i].hi && addr + len <= g_pool[i].end) across = 1;
    pthread_rwlock_unlock(&g_pool_mu);
    if (r) { if (cp->gen != g) { memset(cp, 0, sizeof *cp); cp->gen = g; } cp->p[slot] = r; }
    if (!r && across) { static uint64_t n; uint64_t k = ++n; if (!(k & (k - 1))) LOG("[RED] [vk] %llu ranges across two chunks of a memory pool (ZC_CHUNK; this one %#llx +%#llx): no buffer for them", (unsigned long long)k, (unsigned long long)addr, (unsigned long long)len); }
    return r;
}
uint32_t vk_pool_gen(void) { return __atomic_load_n(&g_pool_gen, __ATOMIC_ACQUIRE); }   // pools added or removed (gfx_vk_exec.c's descriptor set memo: vk_pool_of's results hold while it is unchanged)
static void sparse_buffer_read(vkpool_t *p, uint64_t a, uint64_t n);
int vk_buf_at(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    vkpool_t *p = vk_pool_of(addr, len ? len : 1);
    if (!p) {
        if (nvn_sparse_ranges(addr, len ? len : 1, NULL, NULL)) die("[vk] invalid sparse buffer range %#llx +%#llx", (unsigned long long)addr, (unsigned long long)len);
        return 0;
    }
    if (p->sparse) sparse_buffer_read(p, addr, len > 1 ? len : p->hi - addr);
    *buf = p->buf; *off = addr - p->lo; return 1;
}
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    vkpool_t *p = vk_pool_of(addr, len ? len : 1);
    if (!p || p->sparse) return 0;   // sparse CPU addresses stay PROT_NONE; only page-table readers may access them
    if (buf) *buf = (void *)(uintptr_t)p->lo; if (off) *off = addr - p->lo; return 1;
}
void mtl_alias_drop_pool(const void *pool) { void vk_tex_drop_pool(const void *); vk_tex_drop_pool(pool); }
// The NVN flags of the pool at mem (hle_nvn.c, after mtl_pool_add): a copied pool the CPU maps uncached (CPU_UNCACHED, 0x2) is one the game writes and the GPU reads;
// the game reads GPU results from cached memory, so such a pool is not copied back after each submission
void vk_pool_set_flags(const void *mem, int flags) {
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool; i++) if (g_pool[i].base == (uint64_t)(uintptr_t)mem) g_pool[i].flags = flags;   // (every chunk of it)
    pthread_rwlock_unlock(&g_pool_mu);
}
static uint64_t g_sync_bytes, g_sync_full;   // copied pools: bytes copied by the incremental sync, full copies
// Copied pools: the guest's bytes into the GPU copy. The first sync copies the whole pool; later ones copy only the 64 KB blocks with pages the CPU wrote since the last
// sync (nvn_dirty's write-protect tracking: a block is protected again before it is copied, so a write during the copy is caught by the next sync). An 860 MB
// pool copied whole at every submission (Unicorn Overlord on a Legion Y700 2023) ran at a few frames a second
static void vk_pools_sync_(VkCommandBuffer cb);
void vk_pools_sync(VkCommandBuffer cb) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    int diag = mem_diag_on(); uint64_t t = diag ? mem_diag_ns() : 0, bytes = diag ? g_sync_bytes : 0;
    vk_pools_sync_(cb); if (diag) mem_diag_note(1, t, g_sync_bytes - bytes);
    if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[2] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } }
static void vk_pools_sync_(VkCommandBuffer cb) {
    (void)cb;
    int diag = mem_diag_on(); uint64_t ns[4] = {0}, amount[4] = {0};
    uint64_t reason_count[4] = {0}, reason_bytes[4] = {0};
#define SYNC_MEASURE(k, n, op) do { if (diag) { uint64_t t_ = mem_diag_ns(); op; ns[k] += mem_diag_ns() - t_; amount[k] += (n); } else { op; } } while (0)
    enum { BLK = 64 << 10 };
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool; i++) {
        vkpool_t *p = &g_pool[i]; if (!p->shadow || p->sparse) continue;
        uint8_t *lo = (uint8_t *)(uintptr_t)p->lo; uint64_t size = p->hi - p->lo, st = nvn_dirty_now();
        if (!p->baseline) { p->baseline = malloc(size); if (!p->baseline) die("[RED] [vk] copied-pool baseline allocation failed (%llu bytes)", (unsigned long long)size);
            p->synced = 0; if (mem_diag_on()) VKLOG("[memdiag] copy-back baseline allocated: %.2f MiB", size / 1048576.0); }
        if (!p->span && (p->span = nvn_dirty_span(lo, size))) p->synced = 0;   // tracked only now (nvnMemoryPoolInitialize registers the range after the pool): copied whole once more, protected
        if (!p->synced || !p->span) {   // untracked: every sync copies all of it, as before
            if (diag) { int reason = !p->synced ? 0 : 1; reason_count[reason]++; reason_bytes[reason] += size; }
            if (p->span) SYNC_MEASURE(1, size, nvn_dirty_protect(lo, size));
            SYNC_MEASURE(2, size, memcpy(p->shadow, lo, size)); SYNC_MEASURE(3, size, memcpy(p->baseline, p->shadow, size)); pool_cache_sync(p, 0, 0, size); g_sync_bytes += size; g_sync_full++; p->synced = 1; p->baseline_complete = 0; p->stamp0 = p->stamp = st; continue; }
        // judged against the sync before the last: a write whose fault took its generation before the last sync's stamp but stored it after that sync looked
        // at its block would otherwise never count (its page is writable from then on, and clean by every later stamp). A dirty block is copied twice
        uint64_t first = size, last = 0;
        uint64_t scan_start = diag ? mem_diag_ns() : 0, work_start = ns[1] + ns[2] + ns[3];
        for (uint64_t off = 0; off < size; off += BLK) {
            uint64_t n = size - off < BLK ? size - off : BLK;
            if (!nvn_dirty_since_span(p->span, lo + off, n, p->stamp0)) continue;
            SYNC_MEASURE(1, n, nvn_dirty_protect(lo + off, n));
            SYNC_MEASURE(2, n, memcpy(p->shadow + off, lo + off, n)); g_sync_bytes += n;
            if (off < first) first = off; last = off + n;
            if (p->baseline_complete) SYNC_MEASURE(3, n, memcpy(p->baseline + off, p->shadow + off, n));
        }
        // A full merge already refreshed the baseline; only uploaded blocks changed. A pool synced again with no merge since (no completion) takes a full snapshot.
        if (diag) { ns[0] += mem_diag_ns() - scan_start - (ns[1] + ns[2] + ns[3] - work_start); amount[0] += size; }
        if (!p->baseline_complete) {
            if (diag) { int reason = p->flags & 0x2 ? 2 : 3; reason_count[reason]++; reason_bytes[reason] += size; }
            SYNC_MEASURE(3, size, memcpy(p->baseline, p->shadow, size));
        }
        if (last) pool_cache_sync(p, 0, first, last);
        p->baseline_complete = 0;
        p->stamp0 = p->stamp; p->stamp = st;
    }
    pthread_rwlock_unlock(&g_pool_mu);
    if (diag) for (unsigned k = 0; k < 4; k++) mem_diag_note(6 + k, mem_diag_ns() - ns[k], amount[k]);
    if (diag) mem_diag_baselines(reason_count, reason_bytes);
#undef SYNC_MEASURE
    static uint64_t n, last; if (++n % 600 == 0) { VKLOG("copied pools: %.1f MB synced in the last 600 submissions (%.2f MB each), %llu full copies so far", (g_sync_bytes - last) / 1048576.0, (g_sync_bytes - last) / 600.0 / 1048576.0, (unsigned long long)g_sync_full); last = g_sync_bytes; }
}
// Copied pools after a submission: merge GPU changes against their baseline, preserving independent CPU writes made after the sync. Never-synced pools are left alone.
// A CPU-uncached pool (vk_pool_set_flags) takes back only the ranges the submission's GPU writes covered (sub_gpu_wrote):
// copying 860 MB back after every submission held Unicorn Overlord to a few frames a second
struct vksub; static void pools_copy_back(const struct vksub *s);

// ---------------- submission slots ----------------
#define NSLOT 6
#define MAIN_CBS 32   // (allocated as used: DM_VK_PASS_SPLIT cuts inside passes as well)
// GPU time: a timestamp at the start and end of each submission's main command buffer (one queue: their sum is the time the GPU was busy)
static VkQueryPool g_tsq; uint64_t g_gpu_ns;
// Timestamp counters (ReportCounter TIMESTAMP): each writes a GPU timestamp where it is in the command stream (CQ per slot), and at completion it gets the guest
// clock now less how long before the submission's end the GPU passed it. They used to all get the completion time of their submission: a game timing its GPU
// work between two counters read 0 when both were in one submission and the gap between completions (our CPU replay included) when not. Xenoblade Chronicles 3
// sizes its frame by that time (dynamic resolution): its main pass went between 960x544 and 776x440 every few frames while the camera turned; with GPU times
// the size holds steady
enum { CQ = 64 };
static VkQueryPool g_cq;
#define SCRATCH_BLOCK (8u << 20)
typedef struct { VkBuffer b; VkDeviceMemory m; uint8_t *p; VkDeviceSize size, used; } scratch_blk;
typedef struct { int kind; void *a; void *b; } dfree_t;   // 0 buffer+memory, 1 image+memory, 2 view
typedef struct { int kind; volatile uint32_t *val; uint32_t mode, v; uint64_t addr; uint32_t type; int q; } post_op;   // q: a timestamp counter's query in g_cq, or -1
struct vksub {
    VkCommandPool pool; VkCommandBuffer up, main; int up_used;
    VkCommandBuffer mains[MAIN_CBS]; int nmain_alloc, nmain_used, cb_err;
    VkCommandBuffer ups[MAIN_CBS]; int nup_alloc, nup_used; int nmain_sent;   // upload command buffers in order (one per part sent early), main buffers already submitted   // the submission's main command buffers in order (vk_cmd_split); main = the one being recorded
    struct { VkCommandBuffer up, main; uint64_t pos; int nsent, err; } pq[MAIN_CBS]; int npq, npq_sent;
    int noq; uint64_t oq_tag[64], oq_exp[64];   // occlusion queries recorded in this submission (vk_occ_begin, OQ_PER): their tags and expected sample counts   // parts the recorder ends (vk_cmd_split_async), in order; submitted (or dropped) so far
    uint64_t fence;   // the fence this slot last committed with (0 = never)
    int ncq;          // timestamp counter queries used in this submission (g_cq)
    scratch_blk *blk; int nblk, capblk;
    VkDescriptorPool *dp; int ndp, capdp, dp_cur;
    uint32_t dp_used[9], dp_sets; int dp_counted; int no_ts;   // what pool dp_cur has given out (vk_alloc_set)
    dfree_t *df; int ndf, capdf;
    post_op *post; int npost, cappost;
    struct { uint64_t lo, hi; } gw[64]; int ngw, readback_ranges;   // GPU writes into pool memory in this submission (sub_gpu_wrote), for pools_copy_back: nearby ones merged, and once full each joins the nearest
};
enum { GW_SUB = 64 };
static vksub_t g_slot[NSLOT]; static int g_cur = -1; uint64_t g_cmd_gen;   // g_cmd_gen: main command buffers begun (gfx_vk_exec.c bind cache)
static uint64_t pool_merge_back(vkpool_t *p, uint64_t lo, uint64_t hi) {
    int diag = mem_diag_on(); uint64_t t = diag ? mem_diag_ns() : 0;
    uint64_t bytes = 0;
    uint8_t after[4096];
    // A whole-pool copy overwrote new CPU data even outside GPU writes (reproduced with independent bytes in one cache line).
    for (uint64_t off = lo - p->lo, end = hi - p->lo; off < end; ) {
        size_t n = end - off < sizeof after ? (size_t)(end - off) : sizeof after;
        // Direct scans of mapped memory reached 1 s on Mali; stage once so byte comparisons use CPU memory.
        memcpy(after, p->shadow + off, n);
        const uint8_t *src = after; uint8_t *base = p->baseline + off, *dst = (uint8_t *)(uintptr_t)(p->lo + off);
        if (memcmp(base, src, n)) {
            dm_guest_write_prepare(dst, n);
            for (size_t i = 0; i < n; ) {
                if (base[i] == src[i]) { i++; continue; }
                size_t a = i++; while (i < n && base[i] != src[i]) i++;
                memcpy(dst + a, src + a, i - a); memcpy(base + a, src + a, i - a); bytes += i - a;
            }
        }
        off += n;
    }
    if (diag) mem_diag_note(5, t, hi - lo);
    return bytes;
}
static void pools_copy_back(const struct vksub *s) {
    int diag = mem_diag_on(); uint64_t t = diag ? mem_diag_ns() : 0, bytes = 0;
    uint64_t invalidate_ns = 0, invalidate_calls = 0, invalidate_bytes = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool; i++) { vkpool_t *p = &g_pool[i]; if (!p->shadow || !p->synced) continue;
        uint64_t first = 0, last = p->hi - p->lo;
        // Mali: full invalidation took 13 ms per submission; eligible ranges cover every GPU write.
        // Other shadow bytes stay unchanged; the next sync overwrites whole dirty blocks before snapshotting them.
        if (s->readback_ranges) {
            first = last; last = 0;
            for (int k = 0; k < s->ngw; k++) { uint64_t lo = s->gw[k].lo > p->lo ? s->gw[k].lo : p->lo, hi = s->gw[k].hi < p->hi ? s->gw[k].hi : p->hi;
                if (lo < hi) { if (lo - p->lo < first) first = lo - p->lo; if (hi - p->lo > last) last = hi - p->lo; } }
        }
        if (first < last) {
            uint64_t start = diag && p->noncoherent ? mem_diag_ns() : 0;
            pool_cache_sync(p, 1, first, last);
            if (diag && p->noncoherent) { invalidate_ns += mem_diag_ns() - start; invalidate_calls++; invalidate_bytes += last - first; }
        }
        if (!(p->flags & 0x2) && !s->readback_ranges) { bytes += pool_merge_back(p, p->lo, p->hi); p->baseline_complete = 1; continue; }
        // The baseline stays complete after a merge of the tracked ranges, for NVN CPU_UNCACHED pools too after a submission with an unknown writer: those pools
        // trust the tracked ranges, as before the baseline (an untracked GPU write stays in the GPU copy only and is merged with a later tracked range over it).
        // Taking a full snapshot at the next sync instead copied the whole pool before every submission: Unicorn Overlord's 860 MB CPU_UNCACHED pool, as before
        p->baseline_complete = 1;
        for (int k = 0; k < s->ngw; k++) { uint64_t lo = s->gw[k].lo > p->lo ? s->gw[k].lo : p->lo, hi = s->gw[k].hi < p->hi ? s->gw[k].hi : p->hi;
            if (lo < hi) bytes += pool_merge_back(p, lo, hi); } }
    pthread_rwlock_unlock(&g_pool_mu);
    if (diag) {
        uint64_t total = mem_diag_ns() - t;
        mem_diag_note(2, t, bytes);
        mem_diag_copyback(total, invalidate_ns, invalidate_calls, invalidate_bytes);
        static uint64_t seen, narrowed; if (s->readback_ranges) narrowed++;
        if (++seen <= 3 || seen % 600 == 0) VKLOG("[memdiag] readback coverage: %llu range submissions / %llu total (others retain full cached-pool merges)", (unsigned long long)narrowed, (unsigned long long)seen);
    }
}
int vk_readback_ranges(void) { return g_cur >= 0 && g_slot[g_cur].readback_ranges; }
void vk_readback_unknown(void) { if (g_cur >= 0) g_slot[g_cur].readback_ranges = 0; }
static VkCommandBuffer g_slot_main_cb(void) { return g_slot[g_cur].main; }
// DM_VK_PASS_TIMES=1: a timestamp before and after every render pass (the replay's per-frame line then lists the passes that cost the most GPU time)
enum { PASSQ = 512 };   // passes (and dispatches) timed per submission
static VkQueryPool g_pq;
static int g_pq_full, g_pq_compute;
static uint64_t g_cur_frame;
typedef struct { uint32_t w, h, fmt, draws, fidx; uint64_t shader; } pass_meta;
enum { FPASSQ = 512 }; static int g_fpass;   // passes of the frame so far
void vk_pass_frame(void) { g_fpass = 0; }   // a present: the next pass is the frame's first
static pass_meta g_pmeta[NSLOT][PASSQ]; static int g_npass[NSLOT];
static double g_pacc[FPASSQ]; static uint32_t g_pcnt[FPASSQ]; static pass_meta g_plast[FPASSQ]; static int g_pmax;   // by the pass's place in its frame (the completion thread adds)
static pthread_mutex_t g_pacc_mu = PTHREAD_MUTEX_INITIALIZER;   // the completion thread adds a submission's passes under it; vk_pass_report (presenting thread) takes a snapshot and clears
static int pass_times_on(void) { return g_pq_full && g_pq; }
void vk_pass_ts(int end, uint32_t w, uint32_t h, uint32_t fmt, uint32_t draws) {
    if (!pass_times_on() || g_cur < 0) return; int *n = &g_npass[g_cur]; if (*n >= PASSQ) return;
    vkCmdWriteTimestamp(g_slot_main_cb(), end ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_pq, (uint32_t)(g_cur * PASSQ * 2 + *n * 2 + end));
    if (end) { g_pmeta[g_cur][*n] = (pass_meta){w, h, fmt, draws, (uint32_t)(g_fpass < FPASSQ - 1 ? g_fpass : FPASSQ - 1)}; (*n)++; g_fpass++; }
}
int vk_compute_ts_begin(uint64_t shader) {
    if (!g_pq_compute || !g_pq || g_cur < 0) return 0;
    uint64_t frame = __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED);
    if (!frame || frame % 61) return 0;
    if (shader != 0xaf1120d7c66e144cull && shader != 0x45d59872769a845bull && shader != 0x2cac002da2d8de9full) return 0;
    int n = g_npass[g_cur];
    if (n >= PASSQ) return 0;
    uint32_t q = (uint32_t)(g_cur * PASSQ * 2 + n * 2);
    VkCommandBuffer cb = g_slot_main_cb();
    vkCmdResetQueryPool(cb, g_pq, q, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g_pq, q);
    return 1;
}
void vk_compute_ts_end(uint64_t shader, uint32_t x, uint32_t y, uint32_t z, int indirect) {
    int n = g_npass[g_cur]++;
    vkCmdWriteTimestamp(g_slot_main_cb(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g_pq, (uint32_t)(g_cur * PASSQ * 2 + n * 2 + 1));
    g_pmeta[g_cur][n] = (pass_meta){x, y, PT_DISPATCH, z, indirect != 0, shader};
}
void vk_pass_report(void) {
    { static unsigned n; if (g_bd_on && (++n == 1 || !(n % 4))) VKLOG("barrier dedupe: %llu full barriers dropped, %llu kept (DM_VK_BAR_DEDUPE=0: off)", (unsigned long long)g_bd_dropped, (unsigned long long)g_bd_kept); }   // the most expensive passes since the last report, then the counters start again
    if (!pass_times_on()) return;
    static double pacc[FPASSQ]; static uint32_t pcnt[FPASSQ]; static pass_meta plast[FPASSQ]; int pmax;   // (static: only the presenting thread reports)
    pthread_mutex_lock(&g_pacc_mu); pmax = g_pmax; memcpy(pacc, g_pacc, sizeof pacc); memcpy(pcnt, g_pcnt, sizeof pcnt); memcpy(plast, g_plast, sizeof plast);
    memset(g_pacc, 0, sizeof g_pacc); memset(g_pcnt, 0, sizeof g_pcnt); g_pmax = 0; pthread_mutex_unlock(&g_pacc_mu);
    static int idx[FPASSQ]; int m = pmax; for (int i = 0; i < m; i++) idx[i] = i;
    for (int i = 0; i < m; i++) for (int j = i + 1; j < m; j++) if (pcnt[idx[j]] && (!pcnt[idx[i]] || pacc[idx[j]] / pcnt[idx[j]] > pacc[idx[i]] / pcnt[idx[i]])) { int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    double tot = 0; for (int i = 0; i < m; i++) if (pcnt[i]) tot += pacc[i] / pcnt[i];
    char b[3000]; int o = snprintf(b, sizeof b, "passes by GPU time (%d passes, %.2f ms in passes per frame):", m, tot);
    for (int i = 0; i < m && i < 20 && o < (int)sizeof b - 80; i++) { int k = idx[i]; if (!pcnt[k]) continue;
        if (plast[k].fmt == PT_DISPATCH) o += snprintf(b + o, sizeof b - (size_t)o, " #%d %.2f ms (dispatch %ux%ux%u);", k, pacc[k] / pcnt[k], plast[k].w, plast[k].h, plast[k].draws);
        else o += snprintf(b + o, sizeof b - (size_t)o, " #%d %.2f ms (%ux%u fmt %u, %u draws over %u px wide);", k, pacc[k] / pcnt[k], plast[k].w, plast[k].h, plast[k].fmt, plast[k].draws & 0xffff, plast[k].draws >> 16); }
    { extern uint64_t g_nvn_discards[2]; static uint64_t pd0, pd1; o += snprintf(b + o, sizeof b - (size_t)o, " discards since: colour %llu, depth %llu", (unsigned long long)(g_nvn_discards[0] - pd0), (unsigned long long)(g_nvn_discards[1] - pd1)); pd0 = g_nvn_discards[0]; pd1 = g_nvn_discards[1]; }
    VKLOG("%s", b);
    // the same frame by kind of pass (size, format, one draw or more; dispatches together): where a GPU with ~250 passes a frame spends what the top 20 leave out
    { enum { NG = 64 }; struct { uint32_t w, h, fmt, one; double ms; int n; } g[NG]; int ng = 0;
      for (int i = 0; i < m; i++) { if (!pcnt[i]) continue; const pass_meta *p = &plast[i]; int disp = p->fmt == PT_DISPATCH;
          uint32_t w = disp ? 0 : p->w, h = disp ? 0 : p->h, one = disp ? 2 : (p->draws & 0xffff) <= 1; int k = 0;
          while (k < ng && !(g[k].w == w && g[k].h == h && g[k].fmt == p->fmt && g[k].one == one)) k++;
          if (k == ng) { if (ng == NG) continue; g[ng++] = (typeof(g[0])){w, h, p->fmt, one, 0, 0}; }
          g[k].ms += pacc[i] / pcnt[i]; g[k].n++; }
      for (int i = 0; i < ng; i++) for (int j = i + 1; j < ng; j++) if (g[j].ms > g[i].ms) { typeof(g[0]) t = g[i]; g[i] = g[j]; g[j] = t; }
      o = snprintf(b, sizeof b, "passes by kind (ms per frame, count):");
      for (int i = 0; i < ng && i < 16 && o < (int)sizeof b - 80; i++)
          o += g[i].one == 2 ? snprintf(b + o, sizeof b - (size_t)o, " dispatches %.2f (%d);", g[i].ms, g[i].n)
                             : snprintf(b + o, sizeof b - (size_t)o, " %ux%u fmt %u %s %.2f (%d);", g[i].w, g[i].h, g[i].fmt, g[i].one ? "1 draw" : "draws", g[i].ms, g[i].n);
      VKLOG("%s", b); }
}
// one submission at a time: the game's (hle_nvn.c holds its own lock around them) and the backend's own (texel readback, present)
static pthread_mutex_t g_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fence;   // fence of the last commit
static VkSemaphore g_timeline;   // submission f signals the value f (V.has_timeline), else g_fring[f % NFRING]
#define NFRING 16   // more than the submissions in flight (NSLOT: mtl_sub_begin's slot_recycle waits for the slot's last one)
static VkFence g_fring[NFRING];
static pthread_mutex_t g_done_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_done_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_done;
// Occlusion queries for gfx_vk_exec.c's G8 learning (a pass's first draw counted, to prove it covers the whole target): OQ_PER per slot, reset at the
// submission's start, their results read when the slot is recycled (its submission done) and handed to vk_g8_learned. Precise counts only (the feature)
enum { OQ_PER = 64 };
int g_occ_precise; static VkQueryPool g_oq; static uint8_t g_oq_clean[NSLOT];
int vk_cmd_query(VkCommandBuffer cb, VkQueryPool pool, uint32_t q, int begin, uint32_t flags);
void vk_g8_learned(uint64_t tag, uint64_t samples, uint64_t expect);
static void slots_init(void) {
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    if (V.has_timeline) VKCHK(vkCreateSemaphore(V.dev, &si, NULL, &g_timeline));
    else for (int i = 0; i < NFRING; i++) { VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VKCHK(vkCreateFence(V.dev, &fi, NULL, &g_fring[i])); }
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * NSLOT};
    if (V.props.limits.timestampComputeAndGraphics && vkCreateQueryPool(V.dev, &qi, NULL, &g_tsq)) g_tsq = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo cqi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, NSLOT * CQ};
    if (!g_tsq || vkCreateQueryPool(V.dev, &cqi, NULL, &g_cq)) g_cq = VK_NULL_HANDLE;
    { const char *e = getenv("DM_VK_PASS_TIMES"); g_pq_full = e && atoi(e);
      e = getenv("DM_VK_COMPUTE_TIMES"); g_pq_compute = !g_pq_full && e && atoi(e);
      if (g_pq_full || g_pq_compute) {
          VkQueryPoolCreateInfo pq = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, NSLOT * PASSQ * 2};
          if ((g_pq_compute && !V.props.limits.timestampComputeAndGraphics) || vkCreateQueryPool(V.dev, &pq, NULL, &g_pq)) g_pq = VK_NULL_HANDLE;
          if (g_pq_compute) VKLOG("compute timestamps: %s", g_pq ? "three shaders, every 61 frames" : "unavailable");
      } }
    if (g_occ_precise) { VkQueryPoolCreateInfo oq = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, NSLOT * OQ_PER}; if (vkCreateQueryPool(V.dev, &oq, NULL, &g_oq)) g_oq = VK_NULL_HANDLE; }
    for (int i = 0; i < NSLOT; i++) {
        // not TRANSIENT, and reset by command buffer (see slot_recycle)
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
        VKCHK(vkCreateCommandPool(V.dev, &ci, NULL, &g_slot[i].pool));
        VkCommandBuffer cb[2]; VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_slot[i].pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, cb)); g_slot[i].up = g_slot[i].ups[0] = cb[0]; g_slot[i].main = g_slot[i].mains[0] = cb[1]; g_slot[i].nmain_alloc = 1; g_slot[i].nup_alloc = 1;
    }
}
uint64_t vk_fence_done(void) { return __atomic_load_n(&g_done, __ATOMIC_ACQUIRE); }   // written under g_done_mu (for the waiters) with a release store
int mtl_wait(uint64_t fence, uint64_t timeout_ns);
// Without timeline semaphores only the completion thread waits on the ring's fences, in submission order (a fence tells nothing of the submissions before
// it); everyone else waits for the completion thread to pass the fence (g_done), so a fence is never waited on while the commit resets it for reuse
static void wait_fence(uint64_t f) {
    if (!f) return;
    if (!V.has_timeline) { mtl_wait(f, ~0ull); return; }
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &g_timeline, &f};
    static const char *crumbs; static unsigned crumbs_n; if (!(crumbs_n++ & 63)) crumbs = getenv("DM_VK_CRUMBS");   // (ENV_EVERY, below)
    VkResult r = vkWaitSemaphores(V.dev, &wi, crumbs && atoi(crumbs) ? 5000000000ull : UINT64_MAX);
    if (r == VK_TIMEOUT) {
        void vk_crumbs_report(void);
        VKLOG("[crumbs] timeline fence %llu pending after 5 seconds", (unsigned long long)f);
        vk_crumbs_report();
        r = vkWaitSemaphores(V.dev, &wi, UINT64_MAX);
    }
    if (r != VK_SUCCESS) die("[vk] GPU timeline wait did not complete: %d", r);
}
// The slot's command buffers are reset on the completion thread once its submission is done (completion_main), not when the replay begins them again: an
// implicit reset at vkBeginCommandBuffer took 7% of Xenoblade Chronicles 3's replay thread at a submission's start and more at every part (its battles
// replay ~3,000 draws a frame on a thread that is the frame's limit). The slot is then taken only after the completion thread has passed it (mtl_wait, g_done)
// rather than as soon as the GPU has. DM_VK_X_NOPRERESET=1 (start-up): reset as they are begun
static int g_prereset = -1;
static void slot_recycle(vksub_t *s) {   // the GPU has passed this slot's last submission: free what it held, rewind its allocators
    if (g_prereset < 0) { const char *e = getenv("DM_VK_X_NOPRERESET"); g_prereset = !(e && atoi(e)); }
    if (g_prereset) mtl_wait(s->fence, ~0ull); else wait_fence(s->fence);
    { void oq_collect(vksub_t *s); oq_collect(s); }   // (after the wait: the queries' results are written)
    for (int i = 0; i < s->ndf; i++) {
        dfree_t *d = &s->df[i];
        if (d->kind == 0) { vkDestroyBuffer(V.dev, (VkBuffer)d->a, NULL); if (d->b) vkFreeMemory(V.dev, (VkDeviceMemory)d->b, NULL); }
        else if (d->kind == 1) { vkDestroyImage(V.dev, (VkImage)d->a, NULL); if (d->b) vkFreeMemory(V.dev, (VkDeviceMemory)d->b, NULL); }
        else if (d->kind == 4) { void img_sub_free_(void *); vkDestroyImage(V.dev, (VkImage)d->a, NULL); img_sub_free_(d->b); }
        else if (d->kind == 2) vkDestroyImageView(V.dev, (VkImageView)d->a, NULL);
        else if (d->kind == 3) vkDestroyBufferView(V.dev, (VkBufferView)d->a, NULL);
    }
    s->ndf = 0;
    for (int i = 0; i < s->nblk; i++) s->blk[i].used = 0;
    for (int i = 0; i < s->ndp; i++) vkResetDescriptorPool(V.dev, s->dp[i], 0);
    s->dp_cur = 0; s->dp_counted = -1;
    // The pool is not reset: each command buffer is reset as it is begun again (the pool allows it). A reset of the transient pool made Adreno's driver free the
    // command memory and map it again as the next submission grew (ioctl, mmap and munmap): in Xenoblade Chronicles 3's battles the submission's start took 21%
    // of the replay thread, now 9%, and frames went from about 42 to 38 ms
}
static vksub_t *cur(void) { if (g_cur < 0) die("[vk] no open submission"); return &g_slot[g_cur]; }
int vk_sub_open(void) { return g_cur >= 0; }
int vk_occ_begin(VkCommandBuffer cb) {   // a precise occlusion query around the next draw (inside its pass): its index in the slot, or -1 (none left, no feature)
    if (!g_oq || g_cur < 0) return -1;
    vksub_t *s = &g_slot[g_cur]; if (s->noq == OQ_PER) return -1;
    int q = s->noq; if (!vk_cmd_query(cb, g_oq, (uint32_t)g_cur * OQ_PER + (uint32_t)q, 1, VK_QUERY_CONTROL_PRECISE_BIT)) return -1;
    g_oq_clean[g_cur] = 0; s->oq_tag[q] = 0; s->noq++; return q;
}
void vk_occ_end(VkCommandBuffer cb, int q, uint64_t tag, uint64_t expect) {
    if (q < 0 || g_cur < 0) return;
    vksub_t *s = &g_slot[g_cur]; s->oq_tag[q] = tag; s->oq_exp[q] = expect; vk_cmd_query(cb, g_oq, (uint32_t)g_cur * OQ_PER + (uint32_t)q, 0, 0);
}
void oq_collect(vksub_t *s) {   // (slot_recycle: the slot's submission is done) results not available (a dropped submission) are left out
    if (g_oq) for (int q = 0; q < s->noq; q++) { uint64_t v;
        if (s->oq_tag[q] && vkGetQueryPoolResults(V.dev, g_oq, (uint32_t)(s - g_slot) * OQ_PER + (uint32_t)q, 1, sizeof v, &v, sizeof v, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            vk_g8_learned(s->oq_tag[q], v, s->oq_exp[q]); }
    s->noq = 0;
}
// A long submission is recorded into several command buffers, submitted together in order: Adreno's driver refuses a command buffer past some size at
// vkEndCommandBuffer (VK_ERROR_OUT_OF_HOST_MEMORY), which NEO's handheld frames reached at about the 712th draw. The caller has ended the render pass.
static void vk_cmd_split_(void);
static void pools_readback_barrier(VkCommandBuffer cb);
void vk_cmd_split(void) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    vk_cmd_split_(); if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[6] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } }
// The parts the recorder ended (vk_cmd_split_async), submitted in order once it has passed their end; wait: all of them, waiting for the recorder (before any
// other submission of the replay: a synchronous cut, the commit). A part refused at its end is not sent, nor any after it, and the commit drops the submission,
// as with the synchronous cut. Only the replay thread queues, polls and submits them
int g_parts_pending; uint64_t g_parts_async, g_parts_late;   // parts queued and not yet submitted; parts ended by the recorder; of them submitted only by a wait
VkResult vk_dq_submit_ended(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f); int vk_dq_reached(uint64_t pos); void vk_dq_wait(uint64_t pos);
void vk_tex_jobs_wait(void);   // (gfx_vk_tex.c: deswizzle jobs into the upload buffer's scratch memory, done before any submission that may hold it)
static void parts_flush(vksub_t *s, int wait) {
    if (s->npq_sent < s->npq) vk_tex_jobs_wait();
    while (s->npq_sent < s->npq) {
        typeof(s->pq[0]) *p = &s->pq[s->npq_sent];
        if (!vk_dq_reached(p->pos)) { if (!wait) return; vk_dq_wait(p->pos); g_parts_late++; }
        s->npq_sent++; g_parts_pending = s->npq - s->npq_sent;
        if (s->cb_err || __atomic_load_n(&p->err, __ATOMIC_RELAXED)) {
            if (!s->cb_err) { static int n; if (n++ < 3) VKLOG("[RED] a part of a long submission was refused at its end (part %d)", p->nsent); }
            s->cb_err = 1; continue; }
        VkCommandBuffer cbs[2]; uint32_t n = 0; if (p->up) cbs[n++] = p->up; cbs[n++] = p->main;
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, n, cbs, 0, NULL};
        pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vk_dq_submit_ended(V.q, 1, &si, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_mu);
        if (r) { void vk_crumbs_report(void); vk_crumbs_report(); die("[vk] vkQueueSubmit (part): %d (device lost?)", r); }
        s->nmain_sent = p->nsent;
    }
}
void vk_parts_poll(void) { if (g_cur >= 0) parts_flush(&g_slot[g_cur], 0); }   // (gfx_vk_exec.c prepare_draw, while g_parts_pending)
// vk_cmd_split without waiting for the recorder (DM_VK_MT_REPLAY): it ends this part and begins the next in order with the other calls (vk_dq_end_async), and the
// part is submitted once it has (vk_parts_poll at the next draws, or a wait). The synchronous cut drained at its vkEndCommandBuffer first: in Rise's heavy village
// ~4 cuts a frame, vk_dq_drain 5.2% of the replay thread (84% of it at these cuts), ~70 us each in sched_yield (2026-11-14). DM_VK_ASYNC_SPLIT=0 (start-up): synchronous
// ENV_EVERY(var, name): var = getenv(name), read again once every 64 calls. getenv scans the whole profile (~60 variables) on each call, and these run on
// every submission or cut. shortcut: a live DM_CTL switch reaches them within 64 calls (well under a second)
#define ENV_EVERY(var, name) static const char *var; { static unsigned var##_n; if (!(var##_n++ & 63)) var = getenv(name); }
static int g_asplit = -1;
void vk_cmd_split_async(void) {
    uint64_t vk_dq_end_async(VkCommandBuffer cb, int *err); int vk_dq_begin_async(VkCommandBuffer cb), vk_dq_on(void); void vk_dq_kick(void);
    if (g_asplit < 0) { const char *e = getenv("DM_VK_ASYNC_SPLIT"); g_asplit = !(e && !atoi(e)) && vk_dq_on();
        VKLOG("long submissions' parts: %s", g_asplit ? "ended by the recorder, submitted without a drain (DM_VK_ASYNC_SPLIT=0: synchronous)" : "synchronous cuts"); }
    vksub_t *s = cur(); ENV_EVERY(se, "DM_VK_SUBMIT_SPLIT"); int send = !(se && !atoi(se));
    if (!g_asplit || !send || s->cb_err) { vk_cmd_split(); return; }
    if (s->nmain_used == MAIN_CBS || s->nup_used == MAIN_CBS) return;
    // the next part's buffers first: an allocation drains (only when a submission reaches more parts than this slot ever had)
    if (s->up_used && s->nup_used == s->nup_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->ups[s->nup_alloc])); s->nup_alloc++; }
    if (s->nmain_used == s->nmain_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->mains[s->nmain_alloc])); s->nmain_alloc++; }
    pools_readback_barrier(s->main);
    typeof(s->pq[0]) *p = &s->pq[s->npq]; p->err = 0; p->up = VK_NULL_HANDLE; p->main = s->main; p->nsent = s->nmain_used;
    p->pos = vk_dq_end_async(s->main, &p->err);
    if (s->up_used) { vk_img_barrier_all(s->up); p->up = s->up; p->pos = vk_dq_end_async(s->up, &p->err); s->up = s->ups[s->nup_used++]; s->up_used = 0; }
    if (!p->pos) die("[vk] a part's end could not be queued");
    s->npq++; g_parts_pending = s->npq - s->npq_sent; g_parts_async++;
    { static int n; if (n++ < 3) VKLOG("a long submission: part %d ended by the recorder", s->nmain_used); }
    s->main = s->mains[s->nmain_used++];
    if (!vk_dq_begin_async(s->main)) die("[vk] a part's begin could not be queued");
    g_cmd_gen++; vk_dq_kick();   // (the recorder sleeps until a batch is ready: woken now, the part reaches the GPU sooner)
}
static void vk_cmd_split_(void) {
    vksub_t *s = cur(); if (s->nmain_used == MAIN_CBS || s->nup_used == MAIN_CBS) return;
    vk_tex_jobs_wait();
    pools_readback_barrier(s->main);
    parts_flush(s, 1);   // the parts the recorder ended before this one go first
    if (vkEndCommandBuffer(s->main) < 0) { s->cb_err = 1; static int n; if (n++ < 3) VKLOG("[RED] a part of a long submission was refused at its end (part %d)", s->nmain_used); }
    // what is recorded so far goes to the GPU now, as a submission of its own (with its uploads first): Adreno refuses a single submission past about
    // 700 draws (NEO's handheld frames: VK_ERROR_OUT_OF_HOST_MEMORY at vkEndCommandBuffer whatever the draws were, and in one command buffer or several)
    ENV_EVERY(se, "DM_VK_SUBMIT_SPLIT"); int send = !(se && !atoi(se));   // on unless DM_VK_SUBMIT_SPLIT=0
    if (send && !s->cb_err) {
        VkCommandBuffer cbs[2]; uint32_t n = 0;
        if (s->up_used) { vk_img_barrier_all(s->up); if (vkEndCommandBuffer(s->up) < 0) s->cb_err = 1; cbs[n++] = s->up; }
        cbs[n++] = s->main;
        if (!s->cb_err) {
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, n, cbs, 0, NULL};
            pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vkQueueSubmit(V.q, 1, &si, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_mu);
            if (r) { void vk_crumbs_report(void); vk_crumbs_report(); die("[vk] vkQueueSubmit (part): %d (device lost?)", r); }
            { static int n; if (n++ < 3) VKLOG("a long submission: part %d sent early", s->nmain_used); }
            s->nmain_sent = s->nmain_used;
            if (s->up_used) {   // the next part records its uploads into a fresh upload buffer
                if (s->nup_used == s->nup_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
                    VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->ups[s->nup_alloc])); s->nup_alloc++; }
                s->up = s->ups[s->nup_used++]; s->up_used = 0;
            }
        }
    }
    if (s->nmain_used == s->nmain_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->mains[s->nmain_alloc])); s->nmain_alloc++; }
    s->main = s->mains[s->nmain_used++];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++;
}   // outside a submission nothing may be recorded (present, a pool finalized between frames)
VkCommandBuffer vk_cmd(void) { return cur()->main; }
int vk_cmd_parts_left(void) { vksub_t *s = cur(); return MAIN_CBS - (s->nmain_used > s->nup_used ? s->nmain_used : s->nup_used); }   // parts vk_cmd_split can still begin (gfx_vk_exec.c pass splits)
uint64_t g_up_gen;   // upload command buffers begun (gfx_vk_tex.c lin_copy: once per upload buffer)
VkCommandBuffer vk_upload_cmd(void) {
    vksub_t *s = cur();
    // begun by the recorder in order with the rest when parts are (g_asplit): vkBeginCommandBuffer drained the queue first, ~11% of a packaged texture's upload in Rise (2026-11-14)
    if (!s->up_used) { int vk_dq_begin_async(VkCommandBuffer cb);
        if (!(g_asplit > 0 && vk_dq_begin_async(s->up))) { VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; VKCHK(vkBeginCommandBuffer(s->up, &bi)); }
        s->up_used = 1; g_up_gen++; }
    return s->up;
}
// A slow memory allocation, logged with its size (the first 64 over 5 ms): the hunt's 503 ms frame at the quest's end (2026-11-21) spent 272 ms in the driver's ioctl
// under texture uploads, and the kernel zeroes every page of a new allocation
static void alloc_note(const char *what, VkDeviceSize n, const struct timespec *a) {
    struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b); double ms = (b.tv_sec - a->tv_sec) * 1e3 + (b.tv_nsec - a->tv_nsec) / 1e6;
    static _Atomic int nlog; if (ms >= 5 && atomic_fetch_add(&nlog, 1) < 64) VKLOG("slow memory allocation: %s, %.1f MB in %.1f ms", what, n / 1048576.0, ms);
}
void *vk_scratch(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off) {
    vksub_t *s = cur(); if (!align) align = 16;
    for (int i = 0; i < s->nblk; i++) {
        scratch_blk *b = &s->blk[i]; VkDeviceSize o = (b->used + align - 1) & ~(align - 1);
        if (o + n <= b->size) { b->used = o + n; *buf = b->b; *off = o; return b->p + o; }
    }
    if (s->nblk == s->capblk) { s->capblk = s->capblk ? 2 * s->capblk : 8; s->blk = realloc(s->blk, s->capblk * sizeof *s->blk); }
    scratch_blk *b = &s->blk[s->nblk++]; memset(b, 0, sizeof *b);
    static VkDeviceSize blk = 0; if (!blk) { const char *e = getenv("DM_VK_SCRATCH_MB"); blk = e && atoi(e) > 0 ? (VkDeviceSize)atoi(e) << 20 : SCRATCH_BLOCK; }
    b->size = n > blk ? (n + 0xffff) & ~0xffffull : blk;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, b->size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b->b));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b->b, &req);
    static int sc = -1; if (sc < 0) { const char *e = getenv("DM_VK_SCRATCH_CACHED"); sc = e && atoi(e); }
    uint32_t st = sc ? vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0) : UINT32_MAX;
    if (st == UINT32_MAX) st = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    { static int said; if (!said++) VKLOG("scratch memory: type %u flags %#x (DM_VK_SCRATCH_CACHED=%d)", st, V.mem.memoryTypes[st].propertyFlags, sc); }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, st};
    struct timespec ta; clock_gettime(CLOCK_MONOTONIC, &ta);
    VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &b->m)); VKCHK(vkBindBufferMemory(V.dev, b->b, b->m, 0));
    void *m; VKCHK(vkMapMemory(V.dev, b->m, 0, VK_WHOLE_SIZE, 0, &m)); b->p = m;
    alloc_note("a new scratch block (uploads, staging)", req.size, &ta);
    b->used = n; *buf = b->b; *off = 0; return b->p;
}
static void df_add(int kind, void *a, void *b) {
    if (g_cur < 0) {   // outside a submission (a pool finalized between frames): after everything submitted so far
        wait_fence(g_fence);
        if (kind == 0) { vkDestroyBuffer(V.dev, (VkBuffer)a, NULL); if (b) vkFreeMemory(V.dev, (VkDeviceMemory)b, NULL); }
        else if (kind == 1) { vkDestroyImage(V.dev, (VkImage)a, NULL); if (b) vkFreeMemory(V.dev, (VkDeviceMemory)b, NULL); }
        else if (kind == 4) { void img_sub_free_(void *); vkDestroyImage(V.dev, (VkImage)a, NULL); img_sub_free_(b); }
        else if (kind == 2) vkDestroyImageView(V.dev, (VkImageView)a, NULL);
        else vkDestroyBufferView(V.dev, (VkBufferView)a, NULL);
        return;
    }
    vksub_t *s = cur(); if (s->ndf == s->capdf) { s->capdf = s->capdf ? 2 * s->capdf : 64; s->df = realloc(s->df, s->capdf * sizeof *s->df); }
    s->df[s->ndf++] = (dfree_t){kind, a, b};
}
// Image memory. Small images share blocks: each allocation the driver makes is a mapping of the process (Adreno maps them all), and a game with thousands of textures
// ran towards the kernel's per-process mapping limit (Xenoblade Chronicles 3: about 9,400 driver mappings in its first area, 2,216 of them 172 KB). Images up to
// IMG_SLOT_MAX take a slot of a block (64 slots, 2 MB to IMG_BLOCK bytes), in size classes 2^(k/2) x 4 KB apart (a slot is at most 41% larger than the image); larger ones, or
// ones that need more than 4 KB alignment, get memory of their own
enum { IMG_CLASSES = 18, IMG_BLOCK = 32 << 20 };
#define IMG_SLOT_MAX ((VkDeviceSize)2 << 20)
typedef struct imgblk { VkDeviceMemory m; uint32_t type, cls, nslot, nfree; uint64_t bits[128]; struct imgblk *next; } imgblk;   // bits: 1 = slot free
typedef struct { imgblk *b; uint32_t slot; } imgsub;
static imgblk *g_imgblk[IMG_CLASSES]; static pthread_mutex_t g_imgblk_mu = PTHREAD_MUTEX_INITIALIZER;
static VkDeviceSize img_class_size(int c) { return (c & 1 ? 6144ull : 4096ull) << (c >> 1); }   // 4K, 6K, 8K, 12K, 16K, 24K, ... 2M
VkDeviceMemory vk_image_memory(const VkMemoryRequirements *req, uint32_t type, VkDeviceSize *off, void **sub) {
    *off = 0; *sub = NULL;
    int c = 0; while (c < IMG_CLASSES && img_class_size(c) < req->size) c++;
    if (c == IMG_CLASSES || req->size > IMG_SLOT_MAX || req->alignment > 4096) {   // memory of its own
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req->size, type}; VkDeviceMemory m;
        struct timespec ta; clock_gettime(CLOCK_MONOTONIC, &ta); VkResult r = vkAllocateMemory(V.dev, &ai, NULL, &m); alloc_note("an image's own memory", req->size, &ta);
        return r ? VK_NULL_HANDLE : m;
    }
    pthread_mutex_lock(&g_imgblk_mu);
    imgblk *b = g_imgblk[c]; while (b && (b->type != type || !b->nfree)) b = b->next;
    if (!b) {
        b = calloc(1, sizeof *b); b->type = type; b->cls = (uint32_t)c; VkDeviceSize bs = img_class_size(c) * 64; if (bs < (2 << 20)) bs = 2 << 20; if (bs > IMG_BLOCK) bs = IMG_BLOCK; b->nslot = (uint32_t)(bs / img_class_size(c));   // 64 slots, 2 MB to 32 MB
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, (VkDeviceSize)b->nslot * img_class_size(c), type};
        struct timespec ta; clock_gettime(CLOCK_MONOTONIC, &ta);
        if (vkAllocateMemory(V.dev, &ai, NULL, &b->m)) { pthread_mutex_unlock(&g_imgblk_mu); free(b); return VK_NULL_HANDLE; }
        alloc_note("a new image block", ai.allocationSize, &ta);
        for (uint32_t i = 0; i < b->nslot; i++) b->bits[i >> 6] |= 1ull << (i & 63);
        b->nfree = b->nslot; b->next = g_imgblk[c]; g_imgblk[c] = b;
    }
    uint32_t i = 0; while (!b->bits[i >> 6]) i += 64; i += (uint32_t)__builtin_ctzll(b->bits[i >> 6]);
    b->bits[i >> 6] &= ~(1ull << (i & 63)); b->nfree--;
    pthread_mutex_unlock(&g_imgblk_mu);
    imgsub *s = malloc(sizeof *s); s->b = b; s->slot = i; *sub = s; *off = (VkDeviceSize)i * img_class_size(c);
    return b->m;
}
// Whole, offset-zero allocations retired by the existing image fence path. DM_DYNRES: RE Engine makes its scene targets again at each render scale, and each change
// asked the driver for 2-12 MB allocations again (2026-11-25/26: 6-14 ms each, ~12 ms of the ~45 ms of CPU a change costs, plus the old ones' release). Up to
// SCENE_SPARES freed ones wait, for SCENE_KEEP presents, for an image of the same size and memory type (the image itself is new and starts as before: UNDEFINED,
// then vk_tex_prepare). DM_VK_SCENE_MEMORY=0 (at start-up): off. Log line "scene memory:" every 3000 presents
typedef struct {
    imgsub sub;  // NULL block distinguishes this token from a small image slot
    VkDeviceMemory memory;
    VkDeviceSize size;
    uint32_t type;
    uint64_t retired;
} scene_memory;

enum { SCENE_SPARES = 12, SCENE_KEEP = 18000 };   // (12: covers 3 render scale tiers 1.0 / 0.9 / 0.8 without reallocating 2-12 MB targets)
static scene_memory *spares[SCENE_SPARES];
static unsigned nspare;
static int scene_pressure;
static uint64_t scene_hits, scene_misses;

uint64_t vk_replay_frame_id(void) {
    return __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED);
}

static scene_memory *scene_take(unsigned i) {  // g_imgblk_mu held
    scene_memory *s = spares[i];
    --nspare;
    memmove(spares + i, spares + i + 1, (nspare - i) * sizeof *spares);
    return s;
}

static void scene_discard(scene_memory *s) {
    vkFreeMemory(V.dev, s->memory, NULL);
    free(s);
}

void vk_scene_memory_sweep(int pressure, int report) {
    if (!scene_requirements) return;
    pthread_mutex_lock(&g_imgblk_mu);
    scene_pressure = pressure;
    uint64_t frame = vk_replay_frame_id();
    while (nspare && (pressure || frame - spares[0]->retired >= SCENE_KEEP))
        scene_discard(scene_take(0));
    if (report) VKLOG("scene memory: %llu reused, %llu misses, %u spare blocks",
                      (unsigned long long)scene_hits, (unsigned long long)scene_misses, nspare);
    pthread_mutex_unlock(&g_imgblk_mu);
}

VkDeviceMemory vk_scene_image_memory(VkImage image, const VkMemoryRequirements *req, uint32_t type,
                                      VkDeviceSize *off, void **sub) {
    if (!scene_requirements || req->size <= IMG_SLOT_MAX || req->size > (12ull << 20))
        return vk_image_memory(req, type, off, sub);
    VkImageMemoryRequirementsInfo2 info = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, image};
    VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 r = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    scene_requirements(V.dev, &info, &r);
    *off = 0;
    *sub = NULL;
    if (dedicated.requiresDedicatedAllocation) {
        VkMemoryDedicatedAllocateInfo only = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, image, VK_NULL_HANDLE};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &only, req->size, type};
        VkDeviceMemory m;
        return vkAllocateMemory(V.dev, &ai, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&g_imgblk_mu);
    for (unsigned i = 0; i < nspare; ++i) {
        if (spares[i]->size != req->size || spares[i]->type != type) continue;
        scene_memory *s = scene_take(i);
        scene_hits++;
        *sub = &s->sub;
        pthread_mutex_unlock(&g_imgblk_mu);
        return s->memory;
    }
    scene_misses++;
    int track = !scene_pressure;
    pthread_mutex_unlock(&g_imgblk_mu);
    VkDeviceMemory m = vk_image_memory(req, type, off, sub);
    if (!m) {
        pthread_mutex_lock(&g_imgblk_mu);
        int retry = nspare != 0;
        while (nspare) scene_discard(scene_take(0));
        pthread_mutex_unlock(&g_imgblk_mu);
        if (retry) m = vk_image_memory(req, type, off, sub);
    }
    if (m && track) {
        scene_memory *s = calloc(1, sizeof *s);
        if (s) { s->size = req->size; s->type = type; s->memory = m; *sub = &s->sub; }
    }
    return m;
}

// The slot is free again. A block left empty goes back to the system when another block of its class and memory type has room (one with room stays for the next
// images of the class): the blocks used to be kept for good, so the memory of images dropped while idle (gfx_vk_tex.c img_drop_idle) never left the process
uint64_t g_imgblk_freed;
static void img_sub_free(imgsub *s) {
    if (!s->b) {
        scene_memory *whole = (scene_memory *)s;
        pthread_mutex_lock(&g_imgblk_mu);
        if (scene_pressure) scene_discard(whole);
        else {
            if (nspare == SCENE_SPARES) scene_discard(scene_take(0));
            whole->retired = vk_replay_frame_id();
            spares[nspare++] = whole;
        }
        pthread_mutex_unlock(&g_imgblk_mu);
        return;
    }
    pthread_mutex_lock(&g_imgblk_mu); imgblk *b = s->b; b->bits[s->slot >> 6] |= 1ull << (s->slot & 63); b->nfree++;
    if (b->nfree == b->nslot) { int other = 0; for (imgblk *o = g_imgblk[b->cls]; o && !other; o = o->next) other = o != b && o->type == b->type && o->nfree;
        if (other) { imgblk **pp = &g_imgblk[b->cls]; while (*pp != b) pp = &(*pp)->next; *pp = b->next; vkFreeMemory(V.dev, b->m, NULL); free(b); g_imgblk_freed++; } }
    pthread_mutex_unlock(&g_imgblk_mu); free(s);
}
void vk_defer_free_buffer(VkBuffer b, VkDeviceMemory m) { df_add(0, (void *)b, (void *)m); }
void vk_defer_free_image_sub(VkImage i, void *sub) { df_add(4, (void *)i, sub); }
void img_sub_free_(void *s) { img_sub_free((imgsub *)s); }
void vk_defer_free_image(VkImage i, VkDeviceMemory m) { df_add(1, (void *)i, (void *)m); }
void vk_defer_free_view(VkImageView v) { df_add(2, (void *)v, NULL); }
void vk_defer_free_bview(VkBufferView v) { df_add(3, (void *)v, NULL); }
// Descriptor pools: the allocator counts what each set takes and moves to a new pool before any count runs out. Adreno's driver does not refuse an
// allocation past a pool's sizes: it succeeds and the submission then fails as a whole at vkEndCommandBuffer (VK_ERROR_OUT_OF_HOST_MEMORY; NEO's
// handheld frames with 32-slot texture arrays crossed the old 8192 combined-sampler limit at about the 712th draw)
enum { DP_SETS = 4096 };
static const uint32_t DP_CAP[9] = {[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC] = 16384, [VK_DESCRIPTOR_TYPE_SAMPLER] = 1024, [VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER] = 65536, [VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE] = 1024,
    [VK_DESCRIPTOR_TYPE_STORAGE_IMAGE] = 2048, [VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER] = 4096, [VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER] = 2048,
    [VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER] = 32768, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER] = 4096};
static nvn_hmap g_dsl_need = {.klen = sizeof(VkDescriptorSetLayout)}; static pthread_mutex_t g_dsl_mu = PTHREAD_MUTEX_INITIALIZER;
void vk_dsl_register(VkDescriptorSetLayout l, const VkDescriptorSetLayoutBinding *b, uint32_t n) {   // what one set of this layout takes, by type
    uint32_t *need = calloc(9, sizeof *need);
    for (uint32_t i = 0; i < n; i++) if ((uint32_t)b[i].descriptorType < 9) need[b[i].descriptorType] += b[i].descriptorCount;
    pthread_mutex_lock(&g_dsl_mu); nvn_hm_put(&g_dsl_need, &l, need); pthread_mutex_unlock(&g_dsl_mu);
}
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout l) {
    vksub_t *s = cur();
    const uint32_t *need = NULL;
    // Layouts and their per-type descriptor counts are immutable for the lifetime of the process:
    // cache on the replay thread to avoid a mutex lock + hash table lookup on every new descriptor set.
    if (on_replay_thread()) {
        static struct { VkDescriptorSetLayout l; const uint32_t *need; } dsl_c[256];
        unsigned dk = (unsigned)(((uintptr_t)l >> 4) ^ ((uintptr_t)l >> 12)) & 255u;
        if (dsl_c[dk].l == l) {
            need = dsl_c[dk].need;
        } else {
            pthread_mutex_lock(&g_dsl_mu); need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
            if (need) { dsl_c[dk].l = l; dsl_c[dk].need = need; }
        }
    } else {
        pthread_mutex_lock(&g_dsl_mu); need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
    }
    for (;;) {
        if (s->dp_cur == s->ndp) {
            VkDescriptorPoolSize sz[9]; uint32_t nz = 0;
            for (int t = 0; t < 9; t++) if (DP_CAP[t]) sz[nz++] = (VkDescriptorPoolSize){(VkDescriptorType)t, DP_CAP[t]};
            VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, DP_SETS, nz, sz};
            if (s->ndp == s->capdp) { s->capdp = s->capdp ? 2 * s->capdp : 4; s->dp = realloc(s->dp, s->capdp * sizeof *s->dp); }
            VKCHK(vkCreateDescriptorPool(V.dev, &pi, NULL, &s->dp[s->ndp++]));
        }
        if (s->dp_cur != s->dp_counted) { memset(s->dp_used, 0, sizeof s->dp_used); s->dp_sets = 0; s->dp_counted = s->dp_cur; }
        int fits = s->dp_sets < DP_SETS;
        if (need) for (int t = 0; t < 9 && fits; t++) if (need[t] && s->dp_used[t] + need[t] > DP_CAP[t]) fits = 0;
        if (!fits) { s->dp_cur++; continue; }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, s->dp[s->dp_cur], 1, &l};
        VkDescriptorSet set; VkResult r = vkAllocateDescriptorSets(V.dev, &ai, &set);
        if (r == VK_SUCCESS) { s->dp_sets++; if (need) for (int t = 0; t < 9; t++) s->dp_used[t] += need[t]; return set; }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) die("[vk] vkAllocateDescriptorSets: %d", r);
        s->dp_cur++;
    }
}

// ---------------- submissions: begin, CPU-visible effects, commit ----------------
static void post(post_op o) { vksub_t *s = cur(); if (s->npost == s->cappost) { s->cappost = s->cappost ? 2 * s->cappost : 64; s->post = realloc(s->post, s->cappost * sizeof *s->post); } s->post[s->npost++] = o; }
void mtl_init(void) { vk_init(); }
static int g_shadow_pools;
static void pools_readback_barrier(VkCommandBuffer cb) {
    if (!g_shadow_pools) return;
    // The last part can be dropped after earlier ones were sent; each part must publish its writes for the CPU merge.
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static int g_m5_fast;
void mtl_sub_begin(void) {
    ENV_EVERY(fast, "DM_M2D5_FAST");
    g_m5_fast = fast && *fast == '1';
    vk_init();
    pthread_mutex_lock(&g_sub_lock);
    // the next slot of the ring (g_cur is -1 between submissions, so it cannot say where the ring is: every submission took slot 0 and waited in slot_recycle
    // for the one before to finish on the GPU, which kept the replay of a frame from overlapping the GPU work of the last)
    static int next; g_cur = next; next = (next + 1) % NSLOT; vksub_t *s = &g_slot[g_cur];
    slot_recycle(s);
    s->npost = 0; s->up_used = 0; s->ngw = 0;
    { ENV_EVERY(e, "DM_VK_POOL_READBACK_RANGES"); s->readback_ranges = e && atoi(e); }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    s->main = s->mains[0]; s->nmain_used = 1; s->cb_err = 0; s->up = s->ups[0]; s->nup_used = 1; s->nmain_sent = 0; s->npq = s->npq_sent = 0; g_parts_pending = 0;
    VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++;
    // copied pools: what the game wrote before submitting goes into the GPU copy before any part of the submission can reach the GPU (DM_VK_CB_DRAWS sends
    // parts early; synced at the commit, those parts read the copy as the last submission left it), and only once no earlier submission still reads it
    pthread_rwlock_rdlock(&g_pool_mu); int shadow = 0; for (int i = 0; i < g_npool; i++) shadow |= g_pool[i].shadow != NULL && !g_pool[i].sparse; pthread_rwlock_unlock(&g_pool_mu);
    g_shadow_pools = shadow;
    if (shadow) {
        int diag = mem_diag_on(); uint64_t t = diag ? mem_diag_ns() : 0;
        mtl_wait(g_fence, ~0ull); if (diag) mem_diag_note(0, t, 0);
        vk_pools_sync(NULL);
    }   // (after the completion thread's copy-back of the last submission, not only its GPU work)
    if (g_tsq) { vkCmdResetQueryPool(s->main, g_tsq, 2 * (uint32_t)g_cur, 2); vkCmdWriteTimestamp(s->main, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_tsq, 2 * (uint32_t)g_cur); }
    s->noq = 0; if (g_oq && !g_oq_clean[g_cur]) { vkCmdResetQueryPool(s->main, g_oq, (uint32_t)g_cur * OQ_PER, OQ_PER); g_oq_clean[g_cur] = 1; }   // (outside any pass: reset only if dirty)
    if (g_cq) vkCmdResetQueryPool(s->main, g_cq, (uint32_t)g_cur * CQ, CQ);
    s->ncq = 0;
    g_npass[g_cur] = 0; if (pass_times_on()) vkCmdResetQueryPool(s->main, g_pq, (uint32_t)(g_cur * PASSQ * 2), PASSQ * 2);
    vk_exec_reset();
}
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { post((post_op){1, val, mode, v, 0, 0, -1}); }
void mtl_sub_counter(uint64_t addr, uint32_t type) {
    vksub_t *s = cur(); int q = -1;
    if (g_cq && (type == 0 || type == 0x10) && s->ncq < CQ) { q = g_cur * CQ + s->ncq++; vkCmdWriteTimestamp(vk_cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_cq, (uint32_t)q); }
    post((post_op){2, NULL, 0, 0, addr, type, q});
}
static VkMemoryBarrier2 full_barrier(void) {
    return (VkMemoryBarrier2){VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
}
void vk_img_barrier_all(VkCommandBuffer cb) {
    // the same full barrier again with nothing recorded since on this command buffer orders nothing more (works under DM_VK_MT_REPLAY=1 too via vk_dq_stamp)
    static __thread VkCommandBuffer bd_cb; static __thread uint64_t bd_stamp = ~0ull;
    int mt = vk_dq_on(); uint64_t st = mt ? vk_dq_stamp() : g_rec_stamp;
    if (g_bd_on && cb == bd_cb && st == bd_stamp) { g_bd_dropped++; return; }
    g_bd_kept++;
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    bd_cb = cb; bd_stamp = mt ? vk_dq_stamp() : g_rec_stamp;
}
void vk_gpu_wrote(uint64_t a, uint64_t n);
enum { SPARSE_READY = 128 };
static struct { vkpool_t *p; uint64_t lo, hi, wlo, whi, epoch, stamp, op; int write; } g_sr[SPARSE_READY];
static int g_nsr, g_deferred_scatter;
static uint64_t g_sparse_epoch, g_sparse_op;
static int g_sparse_gpu_dirty, g_sparse_reuse;
static void gpu_wrote(uint64_t a, uint64_t n, uint64_t scatter_delta);
uint64_t g_sparse_gathers;
uint64_t g_sparse_scatters, g_sparse_scatter_bytes;
static uint64_t g_sparse_gather_bytes;
enum { SPARSE_WRITES = 1024 };
static unsigned g_sw_mask = 255;
static struct { uint64_t lo, hi, epoch, scatter_delta; } g_sw[SPARSE_WRITES];
static uint64_t g_nsw, g_sw_oldest;
static void sparse_gpu_write(uint64_t a, uint64_t n, uint64_t scatter_delta) {
    if (!n || n > UINT64_MAX - a) return;
    g_sparse_gpu_dirty = 1;
    uint64_t epoch = g_sparse_epoch + 1;
    for (uint64_t i = g_nsw; i > (g_nsw > g_sw_mask ? g_nsw - (g_sw_mask + 1) : 0);) {
        typeof(*g_sw) *w = &g_sw[(--i) & g_sw_mask]; if (w->epoch != epoch) break;
        if (w->scatter_delta == scatter_delta && a <= w->hi && w->lo <= a + n) { if (a < w->lo) w->lo = a; if (a + n > w->hi) w->hi = a + n; return; }
    }
    unsigned slot = (unsigned)(g_nsw++ & g_sw_mask);
    if (g_nsw > g_sw_mask + 1 && g_sw[slot].epoch > g_sw_oldest) g_sw_oldest = g_sw[slot].epoch;
    g_sw[slot] = (typeof(*g_sw)){a, a + n, epoch, scatter_delta};
}
struct sparse_watch { uint64_t stamp, epoch; int protect; };
static int sparse_watch_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) {
    struct sparse_watch *w = ctx;
    while (n) {
        vkpool_t *p = vk_pool_of(pa, 1); if (!p || p->sparse) return -1;
        uint64_t k = n < p->hi - pa ? n : p->hi - pa;
        if (w->protect) nvn_dirty_protect((const void *)(uintptr_t)pa, k);
        else {
            if (w->epoch < g_sw_oldest || nvn_dirty_since((const void *)(uintptr_t)pa, k, w->stamp)) return 1;
            if (w->epoch != g_sparse_epoch) {
                uint64_t floor = g_nsw > g_sw_mask ? g_nsw - (g_sw_mask + 1) : 0;
                // Epochs are appended in order; older writes cannot invalidate this snapshot.
                for (uint64_t i = g_nsw; i > floor;) {
                    const typeof(*g_sw) *changed = &g_sw[(--i) & g_sw_mask];
                    if (changed->epoch <= w->epoch) break;
                    if (changed->scatter_delta && changed->scatter_delta == va - pa) continue;
                    if (changed->epoch <= g_sparse_epoch && pa < changed->hi && changed->lo < pa + k) return 1;
                }
            }
        }
        va += k; pa += k; n -= k;
    }
    return 0;
}
struct sparse_copy { vkpool_t *p; VkCommandBuffer cb; int scatter, segments; };
static int sparse_copy_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) {
    struct sparse_copy *c = ctx;
    if (va < c->p->lo || va > c->p->hi || n > c->p->hi - va) die("[vk] sparse mapping changed during buffer replay");
    while (n) {
        vkpool_t *p = vk_pool_of(pa, 1);
        if (!p || p->sparse) die("[vk] sparse page has no physical GPU storage: %#llx", (unsigned long long)pa);
        uint64_t k = n < p->hi - pa ? n : p->hi - pa;
        VkBufferCopy r = {pa - p->lo, va - c->p->lo, k};
        if (c->scatter) { uint64_t t = r.srcOffset; r.srcOffset = r.dstOffset; r.dstOffset = t;
            g_sparse_scatters++; g_sparse_scatter_bytes += k;
            vkCmdCopyBuffer(c->cb, c->p->buf, p->buf, 1, &r); gpu_wrote(pa, k, g_sparse_reuse ? va - pa : 0); }
        else vkCmdCopyBuffer(c->cb, p->buf, c->p->buf, 1, &r);
        c->segments++; va += k; pa += k; n -= k;
    }
    return 0;
}
// DM_VK_TRUE_SPARSE=1: a run's VkBuffer is sparse-bound to the physical pools' own memory, so the GPU aliases the pages as NVN's page table does
// and no gather / scatter copy is made. Such a pool has buf and no mem. A run's mapping never changes (hle_nvn.c vrun_set makes a new pool per request).
// Anything the driver refuses turns the mode off for good and the run is copied as before.
uint64_t g_true_sparse_pools, g_true_sparse_bytes;
// 1 while the mode is on and every run used so far is bound: the replay then drops what only the copies needed (gfx_vk_exec.c: scatter batches, pre-pass touches)
// and uniform updates into a run are deferred like any other. A run that had to be copied clears it for good.
int g_true_sparse_on;
// Physical ranges bound into live runs. Two binds of one page (in one run or two) set g_true_sparse_alias for good: uniform updates into runs then land at once,
// as before, since a deferred update is kept by one virtual address and a reader through the other would miss it. Runs stay bound either way.
int g_true_sparse_alias;
enum { TS_REG = 8192 };
static struct { VkDeviceMemory m; uint64_t lo, hi, serial; } g_ts_reg[TS_REG]; static int g_ts_nreg;
static void ts_reg_del(uint64_t serial) { int o = 0; for (int i = 0; i < g_ts_nreg; i++) if (g_ts_reg[i].serial != serial) g_ts_reg[o++] = g_ts_reg[i]; g_ts_nreg = o; }
static int ts_reg_add(uint64_t serial, const VkSparseMemoryBind *b, int n) {   // -> 1 when a page is bound twice (or the table is full: counted as that)
    int alias = 0;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < g_ts_nreg && !alias; j++) alias = g_ts_reg[j].m == b[i].memory && g_ts_reg[j].lo < b[i].memoryOffset + b[i].size && b[i].memoryOffset < g_ts_reg[j].hi;
        if (g_ts_nreg == TS_REG) { alias = 1; continue; }
        g_ts_reg[g_ts_nreg++] = (typeof(*g_ts_reg)){b[i].memory, b[i].memoryOffset, b[i].memoryOffset + b[i].size, serial};
    }
    return alias;
}enum { TS_BINDS = 4096 };
struct sparse_bind { vkpool_t *p; uint64_t align; int n, external, plain; VkSparseMemoryBind b[TS_BINDS]; };
static int sparse_bind_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) {
    struct sparse_bind *c = ctx;
    while (n) {
        vkpool_t *p = vk_pool_of(pa, 1);
        if (!p || p->sparse || !p->buf || !p->mem || c->n == TS_BINDS) return -1;
        uint64_t k = n < p->hi - pa ? n : p->hi - pa;
        if (((va - c->p->lo) | (pa - p->lo)) & (c->align - 1)) return -1;
        if ((k & (c->align - 1)) && va + k != c->p->hi) return -1;
        if (p->zero_copy) c->external = 1; else c->plain = 1;
        c->b[c->n++] = (VkSparseMemoryBind){va - c->p->lo, k, p->mem, pa - p->lo, 0};
        va += k; pa += k; n -= k;
    }
    return 0;
}
void ts_reg_drop(uint64_t serial) { ts_reg_del(serial); }
static int sparse_true_alloc(vkpool_t *p) {
    static int mode = -1; static PFN_vkQueueBindSparse bind_sparse; static struct sparse_bind c;
    if (mode < 0) {
        const char *e = getenv("DM_VK_TRUE_SPARSE"); mode = e && atoi(e);
        uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, NULL);
        VkQueueFamilyProperties qp[16]; if (qn > 16) qn = 16; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, qp);
        bind_sparse = (PFN_vkQueueBindSparse)vkGetDeviceProcAddr(V.dev, "vkQueueBindSparse");   // (the device enables every feature it has, sparseBinding included)
        int able = bind_sparse && (qp[V.qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT);
        if (mode) VKLOG("true sparse: queue flags %#x: %s", qp[V.qf].queueFlags, able ? "on" : "unavailable");
        g_true_sparse_on = mode = mode && able;
    }
    if (!mode) return 0;
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, VK_BUFFER_CREATE_SPARSE_BINDING_BIT, p->hi - p->lo, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer b = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; const char *why = "page table";
    c.p = p; c.n = c.external = c.plain = 0; c.align = 0x1000;   // first pass: which kind of memory lies behind the run
    VkResult r = nvn_sparse_ranges(p->lo, p->hi - p->lo, sparse_bind_range, &c) == 1 && !(c.external && c.plain) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    if (!r) { if (c.external) bi.pNext = &eb; why = "vkCreateBuffer"; r = vkCreateBuffer(V.dev, &bi, NULL, &b); }
    if (!r) {
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b, &req);
        static int said; if (!said++) VKLOG("true sparse: buffer alignment %#llx, memory types %#x", (unsigned long long)req.alignment, req.memoryTypeBits);
        c.n = 0; c.align = req.alignment ? req.alignment : 1; why = "alignment";
        if ((c.align & (c.align - 1)) || nvn_sparse_ranges(p->lo, p->hi - p->lo, sparse_bind_range, &c) != 1) r = VK_ERROR_UNKNOWN;
    }
    if (!r) { VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; why = "vkCreateFence"; r = vkCreateFence(V.dev, &fi, NULL, &fence); }
    if (!r) {
        VkSparseBufferMemoryBindInfo bb = {b, (uint32_t)c.n, c.b};
        VkBindSparseInfo info = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 1, &bb};
        why = "vkQueueBindSparse";
        pthread_mutex_lock(&g_vk_queue_mu); r = bind_sparse(V.q, 1, &info, fence); pthread_mutex_unlock(&g_vk_queue_mu);
        if (!r) r = vkWaitForFences(V.dev, 1, &fence, VK_TRUE, 2000000000ull);
    }
    if (fence) vkDestroyFence(V.dev, fence, NULL);
    if (r) {
        if (r == VK_ERROR_DEVICE_LOST) VKCHK(r);
        if (b) vkDestroyBuffer(V.dev, b, NULL);
        // a run the page granularity or its memory rules out is copied alone; a driver refusal ends the mode
        static unsigned misses; int driver = r != VK_ERROR_UNKNOWN; if (driver) mode = 0;
        g_true_sparse_on = 0;
        if (driver || misses++ < 16) VKLOG("%strue sparse: %s failed (%d) for run %#llx +%#llx: %s", driver ? "[RED] " : "", why, r, (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), driver ? "off, sparse runs are copied" : "this run is copied");
        return 0;
    }
    p->buf = b; p->mem = VK_NULL_HANDLE; g_true_sparse_pools++; g_true_sparse_bytes += p->hi - p->lo;
    if (ts_reg_add(p->serial, c.b, c.n) && !g_true_sparse_alias) {
        g_true_sparse_alias = 1; VKLOG("true sparse: run %#llx +%#llx binds a physical page bound elsewhere: uniform updates into runs land at once from here on", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo));
        vk_end_pass_land();   // (updates deferred so far, as a gather did here)
    }
    static unsigned logs; if (logs++ < 24) VKLOG("true sparse buffer %#llx +%#llx: %d binds, VkBuffer %p", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), c.n, (void *)b);
    return 1;
}
static void sparse_buffer_read(vkpool_t *p, uint64_t a, uint64_t n) {
    if (p->buf ? !p->mem : sparse_true_alloc(p)) return;
    uint64_t lo = a & ~255ull, hi = a + n;
    if (!n || n > p->hi - a || hi > UINT64_MAX - 3) die("[vk] sparse buffer range overflow");
    hi = (hi + 3) & ~3ull;
    int slot = -1;
    for (int i = 0; i < g_nsr; i++) if (g_sr[i].p == p && g_sr[i].lo <= lo && g_sr[i].hi >= hi) {
        // Bindings of one command share the snapshot prepared before its render pass.
        struct sparse_watch watch = {g_sr[i].stamp, g_sr[i].epoch, 0};
        if (g_sr[i].op == g_sparse_op || nvn_sparse_ranges(g_sr[i].lo, g_sr[i].hi - g_sr[i].lo, sparse_watch_range, &watch) == 1) { g_sr[i].op = g_sparse_op; g_sr[i].epoch = g_sparse_epoch; return; }
        if (g_sr[i].lo == lo && g_sr[i].hi == hi) slot = i;
    }
    // A new gather must not overwrite older writes still awaiting writeback.
    if (g_deferred_scatter) vk_sparse_flush();
    if (slot < 0 && g_nsr == SPARSE_READY) {
        for (int i = 0; i < g_nsr; i++) if (!g_sr[i].write && g_sr[i].op != g_sparse_op) { slot = i; g_sr[i].wlo = g_sr[i].whi = 0; break; }
        if (slot < 0) die("[vk] too many sparse buffer ranges in one operation");
    }
    if (slot < 0) slot = g_nsr++;
    if (nvn_sparse_ranges(lo, hi - lo, NULL, NULL) != 1) die("[vk] sparse buffer contains unmapped pages");
    vk_end_pass_land();
    struct sparse_watch watch = {nvn_dirty_now(), g_sparse_epoch, 1};
    if (nvn_sparse_ranges(lo, hi - lo, sparse_watch_range, &watch) != 1) die("[vk] sparse CPU write tracking failed");
    if (!p->buf) { VKCHK(pool_copied_alloc(p, p->hi - p->lo, 0));
        VKLOG("sparse GPU buffer %#llx +%#llx, VkBuffer %p", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), (void *)p->buf); }
    struct sparse_copy c = {p, vk_cmd(), 0, 0};
    vk_img_barrier_all(c.cb);
    if (nvn_sparse_ranges(lo, hi - lo, sparse_copy_range, &c) != 1) die("[vk] sparse gather failed");
    vk_img_barrier_all(c.cb);
    g_sr[slot].p = p; g_sr[slot].lo = lo; g_sr[slot].hi = hi; g_sr[slot].epoch = g_sparse_epoch; g_sr[slot].stamp = watch.stamp; g_sr[slot].op = g_sparse_op; g_sparse_gathers++; g_sparse_gather_bytes += hi - lo;
    static unsigned logs; if (getenv("DM_VK_CRUMBS") && logs++ < 24) VKLOG("sparse gather %#llx +%#llx: %d physical runs, buffer %p offset %#llx",
        (unsigned long long)lo, (unsigned long long)(hi - lo), c.segments, (void *)p->buf, (unsigned long long)(lo - p->lo));
}
void vk_sparse_advance(void) {
    if (g_sparse_gpu_dirty) { g_sparse_epoch++; g_sparse_gpu_dirty = 0; }
    g_sparse_op++;
}
void vk_sparse_defer(void) {
    vk_sparse_advance();
    g_deferred_scatter = 1;
}
void vk_sparse_flush(void) {
    g_deferred_scatter = 0;
    int dirty = 0; for (int i = 0; i < g_nsr; i++) dirty |= g_sr[i].write;
    if (dirty) {
        vk_end_pass_land(); VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
        for (int i = 0; i < g_nsr; i++) if (g_sr[i].write) {
            int covered = 0;
            // Keep the last copy of identical virtual bytes, preserving physical-alias write order.
            for (int j = i + 1; j < g_nsr && !covered; j++)
                covered = g_sr[j].write && g_sr[j].p == g_sr[i].p && g_sr[j].wlo <= g_sr[i].wlo && g_sr[j].whi >= g_sr[i].whi;
            if (covered) continue;
            struct sparse_copy c = {g_sr[i].p, cb, 1, 0};
            if (nvn_sparse_ranges(g_sr[i].wlo, g_sr[i].whi - g_sr[i].wlo, sparse_copy_range, &c) != 1) die("[vk] sparse scatter mapping changed during replay");
        }
        vk_img_barrier_all(cb);
    }
    for (int i = 0; i < g_nsr; i++) g_sr[i].write = 0;
    vk_sparse_advance();
}
void vk_sparse_reset(void) {
    ENV_EVERY(value, "DM_VK_SPARSE_REUSE");
    int reuse = value && atoi(value);
    if (reuse != g_sparse_reuse) VKLOG("sparse reuse %d -> %d: %llu gathers, %llu gathered bytes so far", g_sparse_reuse, reuse,
        (unsigned long long)g_sparse_gathers, (unsigned long long)g_sparse_gather_bytes);
    g_sparse_reuse = reuse;
    ENV_EVERY(history, "DM_M2D_WRITE_HISTORY");
    g_sw_mask = history && atoi(history) ? SPARSE_WRITES - 1 : 255;
    memset(g_sr, 0, sizeof g_sr); g_nsr = 0; g_nsw = g_sw_oldest = g_sparse_epoch = 0; g_sparse_gpu_dirty = 0;
}
struct sparse_check { vkpool_t *p; uint64_t hash; int segments; };
static int sparse_check_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) {
    struct sparse_check *c = ctx;
    while (n) {
        vkpool_t *p = vk_pool_of(pa, 1); if (!p || p->sparse) return -1;
        uint64_t k = n < p->hi - pa ? n : p->hi - pa;
        pool_cache_sync(p, 1, pa - p->lo, pa - p->lo + k);
        const uint8_t *expected = p->shadow ? p->shadow + pa - p->lo : (const uint8_t *)(uintptr_t)pa;
        const uint8_t *actual = c->p->shadow + va - c->p->lo;
        if (memcmp(expected, actual, k)) return -1;
        VKLOG("sparse map %#llx +%#llx -> physical %#llx, source buffer %p +%#llx, destination buffer %p +%#llx",
            (unsigned long long)va, (unsigned long long)k, (unsigned long long)pa, (void *)p->buf, (unsigned long long)(pa - p->lo), (void *)c->p->buf, (unsigned long long)(va - c->p->lo));
        for (uint64_t i = 0; i < k; i++) c->hash = (c->hash ^ actual[i]) * 1099511628211ull;
        c->segments++; va += k; pa += k; n -= k;
    }
    return 0;
}
void vk_sparse_check(uint64_t a, uint64_t n) {
    static int done;
    const char *e = getenv("DM_VK_SPARSE_CHECK");
    if (done || n < (16u << 20) || !e || !atoi(e)) return;
    vkpool_t *p = vk_pool_of(a, n); if (!p || !p->sparse) return;
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(vk_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    vk_cmd_split(); pthread_mutex_lock(&g_vk_queue_mu); VKCHK(vkQueueWaitIdle(V.q)); pthread_mutex_unlock(&g_vk_queue_mu);
    struct sparse_check c = {p, 1469598103934665603ull, 0};
    if (nvn_sparse_ranges(a, n, sparse_check_range, &c) != 1) die("[vk] sparse GPU byte verification failed at %#llx +%#llx", (unsigned long long)a, (unsigned long long)n);
    VKLOG("sparse GPU bytes VERIFIED %#llx +%#llx: %d physical runs, fnv64 %016llx, buffer %p offset %#llx",
        (unsigned long long)a, (unsigned long long)n, c.segments, (unsigned long long)c.hash, (void *)p->buf, (unsigned long long)(a - p->lo)); done = 1;
}
void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) {
    VkBuffer sb, db; VkDeviceSize so, dof;
    if (!n) return;
    if (!vk_buf_at(src, n, &sb, &so) || !vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(1, "buffer copy outside the memory pools (%#llx → %#llx, %llu bytes)", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n); return; }
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    VkBufferCopy r = {so, dof, n}; vkCmdCopyBuffer(cb, sb, db, 1, &r);
    vk_img_barrier_all(cb); vk_gpu_wrote(dst, n);
}
// A run of the game's buffer copies (OP_COPY_B2B, gfx_vk_exec.cumul.c exec_ops, up to 64 in a row) in one go: one pass end and one full barrier before and
// after, and the copies between the same two buffers in one vkCmdCopyBuffer. Each copy used to take a full barrier on each side, and Turnip drains the GPU
// (WAIT_FOR_IDLE and a CCU flush) for every copy command whose destination or size is not 64-byte aligned (tu_clear_blit.cc handle_buffer_unaligned_store):
// Rise's village, MESA_GPU_TRACES 2026-12-01: ~640 copies a frame, ~600 of them unaligned (16-112 bytes), most in runs of 10-50, ~1.1 ms of GPU a frame in
// the copies alone. In order: a copy that reads or writes what an earlier one of the group writes, or writes what an earlier one reads, starts a new group
// (after a barrier); a copy touching a sparse pool, or outside the pools, goes alone as before (sparse memory can alias other pools). DM_VK_COPY_RUN=0 (live):
// each copy alone, as before
static int cr_ov(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; }
typedef struct { uint64_t s, d, n; VkBuffer sb, db; VkDeviceSize so, dof; } cr_t;
uint64_t g_copy_runs, g_copy_run_copies, g_copy_run_cmds;   // groups of 2+ copies, the copies in them, the vkCmdCopyBuffer calls they took (desc-prof)
static void cr_flush(cr_t *g, int n) {
    if (n == 1) { mtl_sub_copy(g[0].s, g[0].d, g[0].n); return; }
    if (!n) return;
    { static unsigned k; if (!(k++ & 63)) for (int i = 0; i < n; i++) for (int j = 0; j < i; j++)   // self-check, 1 group in 64: nothing in it is ordered against another
        if (cr_ov(g[i].d, g[i].n, g[j].d, g[j].n) || cr_ov(g[i].d, g[i].n, g[j].s, g[j].n) || cr_ov(g[i].s, g[i].n, g[j].d, g[j].n)) VKRED_ONCE(116, "buffer copy run: copies %d and %d of a group overlap", j, i); }
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    VkBufferCopy r[64]; int nr = 0;
    for (int i = 0; i <= n; i++) {
        if (nr && (i == n || g[i].sb != g[i - 1].sb || g[i].db != g[i - 1].db)) { vkCmdCopyBuffer(cb, g[i - 1].sb, g[i - 1].db, (uint32_t)nr, r); nr = 0; g_copy_run_cmds++; }
        if (i < n) r[nr++] = (VkBufferCopy){g[i].so, g[i].dof, g[i].n};
    }
    vk_img_barrier_all(cb);
    for (int i = 0; i < n; i++) vk_gpu_wrote(g[i].d, g[i].n);
    g_copy_runs++; g_copy_run_copies += (uint64_t)n;
}
void mtl_sub_copy_run(const uint64_t (*c)[3], int n) {
    static int on = 1; static unsigned k; if (!(k++ & 63)) { const char *e = getenv("DM_VK_COPY_RUN"); on = !(e && *e && !atoi(e)); }
    if (!on || n < 2) { for (int i = 0; i < n; i++) mtl_sub_copy(c[i][0], c[i][1], c[i][2]); return; }
    cr_t g[64]; int ng = 0;
    for (int i = 0; i < n && i < 64; i++) {
        uint64_t s = c[i][0], d = c[i][1], m = c[i][2];
        if (!m) continue;
        vkpool_t *ps = vk_pool_of(s, m), *pd = vk_pool_of(d, m); cr_t e = {s, d, m};
        if (!ps || !pd || ps->sparse || pd->sparse) { cr_flush(g, ng); ng = 0; mtl_sub_copy(s, d, m); continue; }
        int dep = 0; for (int j = 0; j < ng && !dep; j++) dep = cr_ov(d, m, g[j].d, g[j].n) || cr_ov(d, m, g[j].s, g[j].n) || cr_ov(s, m, g[j].d, g[j].n);
        if (dep) { cr_flush(g, ng); ng = 0; }   // (before this copy's buffers are resolved: whatever that records comes after the copies it depends on)
        if (!vk_buf_at(s, m, &e.sb, &e.so) || !vk_buf_at(d, m, &e.db, &e.dof)) { cr_flush(g, ng); ng = 0; mtl_sub_copy(s, d, m); continue; }
        g[ng++] = e;
    }
    cr_flush(g, ng);
}
void mtl_sub_fill(uint64_t dst, uint64_t n, uint32_t value) {
    VkBuffer db; VkDeviceSize dof;
    if (!n) return;
    if (!vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(2, "buffer fill outside the memory pools"); return; }
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    vkCmdFillBuffer(cb, db, dof, n & ~3ull, value);
    vk_img_barrier_all(cb); vk_gpu_wrote(dst, n);
}
// an inline uniform update (UpdateUniformBuffer): the bytes are taken at record time, copied in GPU order from scratch memory
// Inline uniform updates (UpdateUniformBuffer) are deferred instead of ending the render pass (as nvn_mtl.m's ubd_*): a copy cannot run inside a pass, and
// ending it stores every attachment and loads it again in the next pass, which on a tiler is a round trip of the whole tile memory per update (Unity updates
// before nearly every draw: NEO had about 145 passes for 148 draws a frame). NVN applies the update in command order, so a draw after it whose uniform
// binding overlaps it reads a shadow: memory with the deferred updates applied in order (vk_ubd_shadow). The real copies are made in order when a pass
// ends anyway, and at the end of the submission (vk_ubd_land), so later passes, copies, dispatches and the CPU see them as before.
typedef struct { uint64_t lo, hi; VkBuffer sb; VkDeviceSize so; const uint8_t *p; } ubd_t;
enum { UBD_MAX = 512 };
static ubd_t g_ubd[UBD_MAX]; static int g_nubd; uint64_t g_ubd_land_cmds, g_ubd_gen = 1, g_ubd_landed, g_ubd_shadows, g_ubd_direct, g_ubd_bytes, g_ns_submit, g_ubd_superseded;
void vk_end_pass_land(void);
void vk_sub_update(uint64_t dst, const void *data, uint64_t n) {
    VkBuffer db, sb; VkDeviceSize dof, so;
    if (!n) return;
    if (!vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(3, "uniform update outside the memory pools"); return; }
    // an update of exactly the range of a deferred one supersedes it: the older one goes (Unity rewrites the same few constant buffers before every draw,
    // so the list keeps about one entry per buffer region, which keeps the landing to a few copies and the shadows cheap to build)
    for (int i = g_nubd - 1; i >= 0; i--) if (g_ubd[i].lo == dst && g_ubd[i].hi == dst + n) { memmove(&g_ubd[i], &g_ubd[i + 1], sizeof *g_ubd * (size_t)(g_nubd - i - 1)); g_nubd--; g_ubd_gen++; g_ubd_superseded++; break; }
    if (g_nubd == UBD_MAX) vk_end_pass_land();   // too many distinct ranges: they land now
    uint8_t *p = vk_scratch(n, V.props.limits.minUniformBufferOffsetAlignment, &sb, &so); memcpy(p, data, n);   // (aligned: vk_ubd_shadow may bind these bytes directly)
    vkpool_t *pool = vk_pool_of(dst, n);
    if (pool && pool->sparse && !(g_true_sparse_on && !g_true_sparse_alias && pool->buf && !pool->mem)) {   // (a bound run takes the deferred path: its memory is the physical pools' own)
        vk_end_pass_land(); VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
        VkBufferCopy r = {so, dof, n}; vkCmdCopyBuffer(cb, sb, db, 1, &r); vk_img_barrier_all(cb); vk_gpu_wrote(dst, n);
        return;
    }
    g_ubd[g_nubd++] = (ubd_t){dst, dst + n, sb, so, p}; g_ubd_gen++; sparse_gpu_write(dst, n, 0);
}
// the draw bisection (gfx_vk_exec.c draw_allowed): the outcome of this submission
extern int g_bis_on, g_bis_lo, g_bis_hi, g_bis_trace, g_bis_var; void vk_bisect_reset_count(void);
static void vk_bisect_result(int ok) {
    static int done, draws_seen; extern uint32_t g_sub_ops[64]; int nd = (int)(g_sub_ops[25] + g_sub_ops[26]);
    if (done) {   // the found draw: one change per submission, then the draw is no longer traced
        if (g_bis_trace >= 0) {
            static const char *what[] = {"as recorded", "depth bias values 0", "no depth bias", "dummy textures", "vertex offset 0", "zero vertex buffer", "in a new pass", "skipped alone (the rest drawn)", "without their fragment shader", "with zero uniform buffers", "with their quad draws skipped", "with all but their quad draws skipped"};
            VKLOG("bisection: draws from %d on %s: %s", g_bis_trace, what[g_bis_var], ok ? "ACCEPTED" : "refused");
            if (++g_bis_var > 11) { g_bis_trace = -1; g_bis_var = 0; }
        }
        vk_bisect_reset_count(); return; }
    if (!g_bis_on) { if (!ok) { g_bis_on = 1; g_bis_lo = 0; g_bis_hi = nd + 1; draws_seen = nd; VKLOG("bisecting the refused submission's %d draws", nd); } vk_bisect_reset_count(); return; }
    int mid = (g_bis_lo + g_bis_hi) / 2;
    if (ok) g_bis_lo = mid; else g_bis_hi = mid;
    if (g_bis_hi - g_bis_lo <= 1) { done = 1; g_bis_on = 0; g_bis_trace = g_bis_lo; VKLOG("bisection: draw %d of %d is the first the driver refuses (traced in the next submission)", g_bis_lo, draws_seen); }
    vk_bisect_reset_count();
}
void vk_ubd_land_drop(void) { g_nubd = 0; g_ubd_gen++; }
// Landed updates still in flight: their copies are queued but the GPU may not have run them, so memory may not hold them yet; a shadow built on the
// CPU (vk_ubd_read) applies them over memory until their submission completes. Without this a shadow mixed the newest update with the frame before's
// memory (shadows detached from moving characters, far pedestrians flickering).
typedef struct { uint64_t lo, hi, fence; const uint8_t *data; } ubd_infl_t;   // data: the update's bytes in its submission's scratch memory, which is not reused before that submission completes
static ubd_infl_t *g_infl; static int g_ninfl, g_capinfl; uint64_t g_infl_bad;   // (g_infl_bad: the index's self-check, gfx_vk_exec.c desc-prof)
// g_infl by 4 KB page: the entries touching each page, in g_infl's order. vk_ubd_read applied every in-flight entry to every read (a scan of the few thousand
// landed updates of the submissions the GPU has not finished, for a 4-byte handle read too): 80% of vk_ubd_read, ~2.4% of Rise's replay thread in the heavy
// village (2026-11-14). Applying them page by page in order gives the same bytes (pages are disjoint); vk_ubd_read checks 1 read in 256 against the full scan.
// Rebuilt only when infl_prune drops entries (a submission done); entries are appended as they land
enum { IP_SHIFT = 12 };
typedef struct { uint64_t key; uint32_t *idx, n, cap; } ipage_t;   // key: page + 1 (0: an empty slot, which keeps its idx for the next page that takes it)
static ipage_t *g_ip; static uint32_t g_ip_cap, g_ip_used;
static inline uint32_t ip_hash(uint64_t k) { k ^= k >> 31; k *= 0x9E3779B97F4A7C15ull; return (uint32_t)(k >> 32); }
static ipage_t *ip_probe(uint64_t key) { uint32_t m = g_ip_cap - 1; for (uint32_t i = ip_hash(key) & m;; i = (i + 1) & m) if (g_ip[i].key == key || !g_ip[i].key) return &g_ip[i]; }
static void ip_grow(void) {
    uint32_t oc = g_ip_cap; ipage_t *o = g_ip; g_ip_cap = oc ? oc * 2 : 1024;
    if (!(g_ip = calloc(g_ip_cap, sizeof *g_ip))) die("[vk] in-flight update index: out of memory");
    for (uint32_t i = 0; i < oc; i++) if (o[i].key) *ip_probe(o[i].key) = o[i]; else free(o[i].idx);
    free(o);
}
static void ip_add(uint32_t i) {   // g_infl[i] into the pages it touches
    for (uint64_t pg = g_infl[i].lo >> IP_SHIFT; pg <= (g_infl[i].hi - 1) >> IP_SHIFT; pg++) {
        if ((g_ip_used + 1) * 2 > g_ip_cap) ip_grow();
        ipage_t *e = ip_probe(pg + 1);
        if (!e->key) { e->key = pg + 1; e->n = 0; g_ip_used++; }
        if (e->n == e->cap) { e->cap = e->cap ? e->cap * 2 : 8; if (!(e->idx = realloc(e->idx, sizeof *e->idx * e->cap))) die("[vk] in-flight update index: out of memory"); }
        e->idx[e->n++] = i;
    }
}
static void ip_rebuild(void) { for (uint32_t i = 0; i < g_ip_cap; i++) { g_ip[i].key = 0; g_ip[i].n = 0; } g_ip_used = 0; for (int i = 0; i < g_ninfl; i++) ip_add((uint32_t)i); }
static uint64_t g_infl_pruned_at;   // vk_fence_done() at the last prune: entries landed since belong to later submissions, so nothing more can go before it moves
static void infl_prune(void) {
    uint64_t done = vk_fence_done(); if (done == g_infl_pruned_at) return; g_infl_pruned_at = done;
    int o = 0;
    for (int i = 0; i < g_ninfl; i++) if (g_infl[i].fence > done) g_infl[o++] = g_infl[i];
    if (o != g_ninfl) { g_ninfl = o; ip_rebuild(); }
}
static void sub_gpu_wrote(uint64_t a, uint64_t n);
static int sub_wrote_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) { (void)va; (void)ctx; sub_gpu_wrote(pa, n); return 0; }
void vk_ubd_land(VkCommandBuffer cb) {   // outside a render pass
    if (!g_nubd) return;
    infl_prune();
    for (int i = 0; i < g_nubd; i++) {
        if (g_ninfl == g_capinfl) { g_capinfl = g_capinfl ? 2 * g_capinfl : 256; g_infl = realloc(g_infl, sizeof *g_infl * (size_t)g_capinfl); }
        // (the bytes used to be copied into the heap here: a malloc, memcpy and free of up to 64 KB per update, for bytes the scratch memory keeps anyway)
        g_infl[g_ninfl++] = (ubd_infl_t){g_ubd[i].lo, g_ubd[i].hi, g_fence + 1, g_ubd[i].p};   // the fence of the submission being recorded
        ip_add((uint32_t)(g_ninfl - 1));
    }
    vk_img_barrier_all(cb);
    // The copies between the same two buffers in one vkCmdCopyBuffer (up to 64 regions), as mtl_sub_copy_run does for the game's copies: Turnip drains the GPU
    // for each copy command with a destination or size that is not 64-byte aligned, and Rise's village lands ~230 updates a frame of 16-112 bytes. A range that
    // overlaps one already in the command ends it, with a barrier, so the later bytes win as in command order (DM_VK_COPY_RUN=0: one command each, as before)
    { static int run = 1; static unsigned k; if (!(k++ & 63)) { const char *e = getenv("DM_VK_COPY_RUN"); run = !(e && *e && !atoi(e)); }
      VkBufferCopy r[64]; uint64_t rlo[64], rhi[64]; int nr = 0; VkBuffer rsb = VK_NULL_HANDLE, rdb = VK_NULL_HANDLE;
      for (int i = 0; i < g_nubd; i++) { VkBuffer db; VkDeviceSize dof; uint64_t lo = g_ubd[i].lo, hi = g_ubd[i].hi; if (!vk_buf_at(lo, hi - lo, &db, &dof)) continue;
          int ov = 0; for (int j = 0; j < nr && !ov; j++) ov = lo < rhi[j] && rlo[j] < hi;
          if (nr && (!run || ov || nr == 64 || g_ubd[i].sb != rsb || db != rdb)) { vkCmdCopyBuffer(cb, rsb, rdb, (uint32_t)nr, r); g_ubd_land_cmds++; nr = 0; if (ov && run) vk_img_barrier_all(cb); }
          rsb = g_ubd[i].sb; rdb = db; rlo[nr] = lo; rhi[nr] = hi; r[nr++] = (VkBufferCopy){g_ubd[i].so, dof, hi - lo};
          sub_gpu_wrote(lo, hi - lo);
          { vkpool_t *p = vk_pool_of(lo, 1); if (p && p->sparse && p->buf && !p->mem) nvn_sparse_ranges(lo, hi - lo, sub_wrote_range, NULL); }   // a copied physical pool reads it back by its own address
      }
      if (nr) { vkCmdCopyBuffer(cb, rsb, rdb, (uint32_t)nr, r); g_ubd_land_cmds++; } }
    vk_img_barrier_all(cb);
    g_ubd_landed += (uint64_t)g_nubd; g_nubd = 0; g_ubd_gen++;
}
static __attribute__((noinline)) void *ovc_tls_raw(void) { static _Thread_local struct { uint64_t addr, size, gen; int overlaps; } t[128]; return t; }
#define ovc_tls() ((ovc_t *)ovc_tls_raw())
int vk_ubd_overlaps(uint64_t a, uint64_t n) {
    if (!g_nubd) return 0;
    // This caches the deferred list only, never a GPU hazard or the contents of a buffer.
    typedef struct { uint64_t addr, size, gen; int overlaps; } ovc_t;
    static ovc_t rcached[128];   // (the replay thread's in a plain static, other threads' through ovc_tls: vk_pool_of)
    ovc_t *cached; if (on_replay_thread()) cached = rcached; else cached = ovc_tls();
    unsigned k = (unsigned)((a >> 4) ^ (a >> 12) ^ (n * 2654435761u)) % 128;
    if (cached[k].gen == g_ubd_gen && cached[k].addr == a && cached[k].size == n)
        return cached[k].overlaps;
    int overlaps = 0;
    for (int i = 0; i < g_nubd; i++) if (g_ubd[i].lo < a + n && a < g_ubd[i].hi) {
        overlaps = 1;
        break;
    }
    cached[k] = (typeof(*cached)){a, n, g_ubd_gen, overlaps};
    return overlaps;
}
// GPU writes to pool memory (buffer copies and fills, texture → buffer copies, storage buffers of dispatches) whose submission may not have completed:
// until it has, a CPU read of that memory (vk_ubd_read: a shadow, a handle in a uniform buffer) may see the bytes from before them or after them
typedef struct { uint64_t lo, hi, fence; } gpuw_t; enum { GW_MAX = 1024 };
static gpuw_t g_gw[GW_MAX]; static int g_ngw; uint64_t g_ubd_racy;
static uint64_t g_gw_epoch = 1;
static void sub_gpu_wrote(uint64_t a, uint64_t n) {   // into the open submission's list (pools_copy_back)
    if (g_cur < 0 || !n) return;
    vksub_t *s = &g_slot[g_cur]; uint64_t lo = a, hi = a + n, bd = ~0ull; int best = -1;
    for (int k = 0; k < s->ngw; k++) { uint64_t d = lo > s->gw[k].hi ? lo - s->gw[k].hi : s->gw[k].lo > hi ? s->gw[k].lo - hi : 0; if (d < bd) { bd = d; best = k; } }
    if (best >= 0 && (bd <= 65536 || s->ngw == GW_SUB)) { if (lo < s->gw[best].lo) s->gw[best].lo = lo; if (hi > s->gw[best].hi) s->gw[best].hi = hi; }
    else { s->gw[s->ngw].lo = lo; s->gw[s->ngw].hi = hi; s->ngw++; }
}
static void gpu_wrote(uint64_t a, uint64_t n, uint64_t scatter_delta);
static int sparse_wrote_range(uint64_t va, uint64_t pa, uint64_t n, void *ctx) { (void)va; (void)ctx; gpu_wrote(pa, n, 0); return 0; }
static void gpu_wrote(uint64_t a, uint64_t n, uint64_t scatter_delta) {
    sparse_gpu_write(a, n, scatter_delta);
    if (n > UINT64_MAX - a) die("[vk] GPU write range overflow");
    // a true sparse run: the write is in the physical pools' memory already; record it there too, as the scatter did
    for (int i = 0; i < g_nsr; i++) if (a < g_sr[i].hi && g_sr[i].lo < a + n) {
        uint64_t lo = a > g_sr[i].lo ? a : g_sr[i].lo, hi = a + n < g_sr[i].hi ? a + n : g_sr[i].hi;
        lo &= ~3ull; hi = (hi + 3) & ~3ull;
        if (!g_sr[i].write || lo < g_sr[i].wlo) g_sr[i].wlo = lo;
        if (!g_sr[i].write || hi > g_sr[i].whi) g_sr[i].whi = hi;
        g_sr[i].write = 1;
    }
    uint64_t f = g_fence + 1;
    for (int i = g_ngw - 1; i >= 0 && g_gw[i].fence == f; i--) if (g_gw[i].lo <= a && a + n <= g_gw[i].hi) return;
    { vkpool_t *p = n ? vk_pool_of(a, 1) : NULL; if (p && p->sparse && p->buf && !p->mem) nvn_sparse_ranges(a, n, sparse_wrote_range, NULL); }
    if (g_ngw == GW_MAX) { uint64_t done = vk_fence_done(); int o = 0; for (int i = 0; i < g_ngw; i++) if (g_gw[i].fence > done) g_gw[o++] = g_gw[i]; g_ngw = o; }
    if (g_ngw == GW_MAX) { memmove(g_gw, g_gw + 1, sizeof *g_gw * (GW_MAX - 1)); g_ngw--; }
    g_gw[g_ngw++] = (gpuw_t){a, a + n, f};
    g_gw_epoch++;
    sub_gpu_wrote(a, n);
}
void vk_gpu_wrote(uint64_t a, uint64_t n) { gpu_wrote(a, n, 0); }
static int gpu_pending_scan(uint64_t a, uint64_t n) {
    if (!g_ngw) return 0;
    uint64_t done = vk_fence_done();
    // Entries are appended in submission order, so the completed prefix cannot overlap in flight.
    for (int i = g_ngw - 1; i >= 0 && g_gw[i].fence > done; i--)
        if (g_gw[i].lo < a + n && a < g_gw[i].hi) return 1;
    return 0;
}
int vk_gpu_pending(uint64_t a, uint64_t n) {
    if (!g_m5_fast) return gpu_pending_scan(a,n);
    // Completion can only remove pending writes. Appending one invalidates negative answers.
    static _Thread_local struct { uint64_t a,n,epoch; } negatives[64];
    unsigned k=(unsigned)((a>>2)^(a>>12)^n)&63;
    if (negatives[k].epoch==g_gw_epoch && negatives[k].a==a && negatives[k].n==n) return 0;
    int pending=gpu_pending_scan(a,n);
    if (!pending) negatives[k]=(typeof(*negatives)){a,n,g_gw_epoch};
    return pending;
}
// what a GPU read of [a, a + n) sees at this point of the command stream, into dst (memory, then the deferred updates in order)
void vk_ubd_read(uint64_t a, uint64_t n, uint8_t *dst) {
    // shortcut: the race check (a diagnostic: the read is the same either way) samples 1 read in 32, so g_ubd_racy counts ~1/32 of them; at every read it was 10% of the
    // replay thread in Rise's heavy village views (the in-flight write list scanned for each constant buffer copy). A race that matters repeats and is still caught
    static unsigned rk;
    if (!(__atomic_fetch_add(&rk, 1, __ATOMIC_RELAXED) & 31) && vk_gpu_pending(a, n)) { static int k; g_ubd_racy++; if (k < 20) { k++; int cov = 0; for (int i = 0; i < g_nubd; i++) if (g_ubd[i].lo <= a && a + n <= g_ubd[i].hi) cov = 1;
        VKLOG("[RED] a CPU read of %#llx +%llu (%s) overlaps a GPU write not known to be complete", (unsigned long long)a, (unsigned long long)n, cov ? "covered by a deferred update" : "partly from memory"); } }
    vkpool_t *pool = vk_pool_of(a, n);
    static int diag = -1; if (diag < 0) { const char *e = getenv("DM_VK_UBD_DIAG"); diag = e && atoi(e); }
    static uint8_t *tmp; static uint64_t dn[4], dbytes[4], dread[4], dwrite[4]; uint8_t *out = dst; struct timespec t0, t1, t2;
    int kind = pool && pool->sparse ? 0 : pool && pool->zero_copy ? 1 : pool ? 2 : 3;
    if (diag && n <= 65536) { if (!tmp) tmp = malloc(65536); out = tmp; clock_gettime(CLOCK_MONOTONIC, &t0); }
    if ((pool && pool->sparse) || (!pool && nvn_sparse_ranges(a, n, NULL, NULL))) {
        uint64_t nvn_sparse_copy(const void *, void *, uint64_t, uint64_t);
        if (nvn_sparse_copy(NULL, out, a, n)) die("[vk] CPU read of an unmapped sparse buffer");
    } else memcpy(out, (const void *)(uintptr_t)a, n);
    if (out != dst) { clock_gettime(CLOCK_MONOTONIC, &t1); memcpy(dst, out, n); clock_gettime(CLOCK_MONOTONIC, &t2);
        dn[kind]++; dbytes[kind] += n; dread[kind] += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + t1.tv_nsec - t0.tv_nsec); dwrite[kind] += (uint64_t)((t2.tv_sec - t1.tv_sec) * 1000000000ll + t2.tv_nsec - t1.tv_nsec);
        if ((dn[0] + dn[1] + dn[2] + dn[3]) % 20000 == 0) { static const char *const kn[4] = {"sparse", "zero-copy", "copied", "no pool"};
            for (int k = 0; k < 4; k++) if (dn[k]) VKLOG("ubd-diag %s: %llu reads, %.1f KB average, read %.2f ns/KB, write into the shadow %.2f ns/KB", kn[k], (unsigned long long)dn[k],
                dbytes[k] / 1024.0 / dn[k], dread[k] * 1024.0 / dbytes[k], dwrite[k] * 1024.0 / dbytes[k]); } }
    if (g_ninfl && n && g_ip_cap) { uint64_t done = vk_fence_done();
        static unsigned nchk; static uint8_t *chk; int check = !(++nchk & 255) && n <= 65536;   // self-check, 1 read in 256: the full scan into a copy
        if (check) { if (!chk) chk = malloc(65536); if (!chk) check = 0; else memcpy(chk, dst, n); }
        for (uint64_t pg = a >> IP_SHIFT; pg <= (a + n - 1) >> IP_SHIFT; pg++) {
            const ipage_t *e = ip_probe(pg + 1); if (!e->key) continue;
            uint64_t clo = pg << IP_SHIFT > a ? pg << IP_SHIFT : a, chi = (pg + 1) << IP_SHIFT < a + n ? (pg + 1) << IP_SHIFT : a + n;   // this page's part of the read
            for (uint32_t j = 0; j < e->n; j++) { const ubd_infl_t *x = &g_infl[e->idx[j]]; if (x->fence <= done) continue;
                uint64_t lo = x->lo > clo ? x->lo : clo, hi = x->hi < chi ? x->hi : chi;
                if (lo < hi) memcpy(dst + (lo - a), x->data + (lo - x->lo), hi - lo); } }
        if (check) {
            for (int i = 0; i < g_ninfl; i++) { if (g_infl[i].fence <= done) continue; uint64_t lo = g_infl[i].lo > a ? g_infl[i].lo : a, hi = g_infl[i].hi < a + n ? g_infl[i].hi : a + n;
                if (lo < hi) memcpy(chk + (lo - a), g_infl[i].data + (lo - g_infl[i].lo), hi - lo); }
            if (memcmp(chk, dst, n)) { g_infl_bad++; VKRED_ONCE(64, "in-flight update index: a read differs from the full scan (%#llx +%llu)", (unsigned long long)a, (unsigned long long)n); } } }
    for (int i = 0; i < g_nubd; i++) { uint64_t lo = g_ubd[i].lo > a ? g_ubd[i].lo : a, hi = g_ubd[i].hi < a + n ? g_ubd[i].hi : a + n;
        if (lo < hi) memcpy(dst + (lo - a), g_ubd[i].p + (lo - g_ubd[i].lo), hi - lo); }
}
// a uniform binding [a, a + n) that deferred updates overlap: its shadow (0 when none overlaps). Shadows are kept per (address, size) until the next update.
int vk_ubd_shadow(uint64_t a, uint64_t n, VkBuffer *buf, VkDeviceSize *off) {
    if (!g_nubd || !vk_ubd_overlaps(a, n)) return 0;   // (a binding no deferred update touches reads memory on the GPU, after the in-flight copies: no shadow needed)
    // The latest deferred update over the binding, when it covers all of it, is all the binding sees (updates apply in order): its own bytes, the scratch copy
    // vk_sub_update made, are the shadow, at no copy. Rise updates a constant buffer before nearly every draw (~3,000 updates a frame in the heavy village views),
    // which moved g_ubd_gen and made each draw build its shadow again: vk_ubd_read was 10.7% of the replay thread there, scanning the deferred list per copy
    { VkDeviceSize al = V.props.limits.minUniformBufferOffsetAlignment;
      for (int i = g_nubd - 1; i >= 0; i--) if (g_ubd[i].lo < a + n && a < g_ubd[i].hi) {
          if (g_ubd[i].lo <= a && a + n <= g_ubd[i].hi && (g_ubd[i].so + (a - g_ubd[i].lo)) % al == 0) { *buf = g_ubd[i].sb; *off = g_ubd[i].so + (a - g_ubd[i].lo);
              if (!(g_ubd_direct++ & 255) && n <= 65536) { static uint8_t *vt; if (!vt) vt = malloc(65536);   // self-check, 1 in 256: the shadow it replaces holds the same bytes
                  if (vt) { vk_ubd_read(a, n, vt); if (memcmp(vt, g_ubd[i].p + (a - g_ubd[i].lo), n)) VKRED_ONCE(62, "uniform update bound directly differs from its shadow: %#llx +%llu", (unsigned long long)a, (unsigned long long)n); } }
              return 1; }
          break; } }
    enum { NC = 64 }; static struct { uint64_t a, n, gen; VkBuffer b; VkDeviceSize o; } c[NC];
    unsigned k = (unsigned)((a ^ n * 0x9E3779B97F4A7C15ull) >> 6) % NC;
    extern int g_x_noshc; if (c[k].a == a && c[k].n == n && c[k].gen == g_ubd_gen && !g_x_noshc) { *buf = c[k].b; *off = c[k].o; return 1; }
    uint8_t *d = vk_scratch(n, V.props.limits.minUniformBufferOffsetAlignment, buf, off); vk_ubd_read(a, n, d); g_ubd_bytes += n;
    c[k].a = a; c[k].n = n; c[k].gen = g_ubd_gen; c[k].b = *buf; c[k].o = *off; g_ubd_shadows++;
    return 1;
}
void mtl_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }
void mtl_exec_rest(const uint64_t *h, int n) { (void)h; (void)n; }

// completion: a queue of committed submissions, each with its CPU-visible effects
typedef struct cpend { uint64_t fence, frame; post_op *ops; int n; int slot, rslot; int npass; pass_meta pmeta[PASSQ]; struct cpend *next; } cpend;
static cpend *g_ch, *g_ct; static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_ccv = PTHREAD_COND_INITIALIZER;
uint64_t guest_ns(void);
static uint64_t gpu_ticks(void) { uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; } return g * 12 / 625; }
// GPU time per NVN frame (the sum of its submissions' timestamp spans), for the timing line's GPU column: the frame a submission belongs to is the one being replayed
static uint64_t g_frame_gpu[64], g_frame_gpu_of[64];
void mtl_set_frame(uint64_t f) { __atomic_store_n(&g_cur_frame, f, __ATOMIC_RELAXED); }
double mtl_gpu_ms(uint64_t f) { return g_frame_gpu_of[f % 64] == f + 1 ? g_frame_gpu[f % 64] / 1e6 : -1; }
double vk_gpu_ms_recent(void) {   // the latest finished frame's GPU time among the last 8 (-1: none known)
    uint64_t f = __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED);
    for (uint64_t k = 2; k < 8 && k <= f; k++) { double g = mtl_gpu_ms(f - k); if (g >= 0) return g; }
    return -1;
}
// DM_VK_PASS_SPIKE=<ms> (read at start-up, with DM_VK_PASS_TIMES; default 25): a frame whose timed passes and dispatches, or whose submissions, take more than that lists its costliest
// ones, to find what a one-frame GPU spike drew (Tears of the Kingdom: 25-180 ms frames among 10-13 ms ones while fighting). Completion thread only
static uint64_t g_sf_frame = ~0ull; static struct { double ms; pass_meta m; } g_sf[PASSQ * 4]; static int g_nsf; static double g_sf_tot;
static void pass_spike_add(double ms, const pass_meta *m) { g_sf_tot += ms; if (g_nsf < PASSQ * 4) { g_sf[g_nsf].ms = ms; g_sf[g_nsf].m = *m; g_nsf++; } }
static void pass_spike_flush(void) {
    static double lim = -1; if (lim < 0) { const char *e = getenv("DM_VK_PASS_SPIKE"); lim = e && atof(e) > 0 ? atof(e) : 25; }
    double fg = g_sf_frame != ~0ull ? mtl_gpu_ms(g_sf_frame) : -1;   // the frame's submissions end to end: a spike outside the timed passes shows as the difference
    if (g_sf_frame != ~0ull && (g_sf_tot > lim || fg > lim)) {
        for (int i = 0; i < g_nsf && i < 6; i++) for (int j = i + 1; j < g_nsf; j++) if (g_sf[j].ms > g_sf[i].ms) { __typeof__(g_sf[0]) x = g_sf[i]; g_sf[i] = g_sf[j]; g_sf[j] = x; }
        char b[1200]; int o = snprintf(b, sizeof b, "GPU spike: frame %llu, %.2f ms in %d passes and dispatches (frame GPU %.2f ms, %.2f outside them):", (unsigned long long)g_sf_frame, g_sf_tot, g_nsf, fg, fg - g_sf_tot);
        for (int i = 0; i < g_nsf && i < 6 && o < (int)sizeof b - 100; i++) { const pass_meta *m = &g_sf[i].m;
            if (m->fmt == PT_DISPATCH) o += snprintf(b + o, sizeof b - (size_t)o, " #%u %.2f ms (dispatch %ux%ux%u);", m->fidx, g_sf[i].ms, m->w, m->h, m->draws);
            else o += snprintf(b + o, sizeof b - (size_t)o, " #%u %.2f ms (%ux%u fmt %u, %u draws);", m->fidx, g_sf[i].ms, m->w, m->h, m->fmt, m->draws & 0xffff); }
        VKLOG("%s", b);
    }
    g_nsf = 0; g_sf_tot = 0;
}
static void *completion_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "dm-vk-complete");
    for (;;) {
        pthread_mutex_lock(&g_cmu);
        while (!g_ch) pthread_cond_wait(&g_ccv, &g_cmu);
        cpend *c = g_ch; pthread_mutex_unlock(&g_cmu);
        if (V.has_timeline) wait_fence(c->fence); else { VkResult r = vkWaitForFences(V.dev, 1, &g_fring[c->fence % NFRING], VK_TRUE, UINT64_MAX); if (r != VK_SUCCESS) die("[vk] GPU fence wait did not complete: %d", r); }
        if (g_shadow_pools && c->rslot >= 0) pools_copy_back(&g_slot[c->rslot]);
        uint64_t tend = 0;
        if (g_tsq && c->slot >= 0) { uint64_t t[2]; if (vkGetQueryPoolResults(V.dev, g_tsq, 2 * (uint32_t)c->slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            tend = t[1];
            if (t[1] > t[0]) { uint64_t ns = (uint64_t)((double)(t[1] - t[0]) * V.props.limits.timestampPeriod); g_gpu_ns += ns; int k = (int)(c->frame % 64);
              if (g_frame_gpu_of[k] != c->frame + 1) { g_frame_gpu[k] = 0; g_frame_gpu_of[k] = c->frame + 1; } g_frame_gpu[k] += ns; } } }
        if (g_pq && g_pq_compute && c->slot >= 0 && c->npass) {
            uint64_t t[PASSQ * 2];
            VkResult r = vkGetQueryPoolResults(V.dev, g_pq, (uint32_t)(c->slot * PASSQ * 2), (uint32_t)c->npass * 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT);
            if (r == VK_SUCCESS) for (int i = 0; i < c->npass; i++) {
                const pass_meta *m = &c->pmeta[i];
                if (t[2 * i + 1] < t[2 * i]) continue;
                double us = (double)(t[2 * i + 1] - t[2 * i]) * V.props.limits.timestampPeriod / 1000.0;
                VKLOG("compute sample frame=%llu shader=%016llx us=%.3f groups=%ux%ux%u indirect=%u",
                      (unsigned long long)c->frame, (unsigned long long)m->shader, us, m->w, m->h, m->draws, m->fidx);
            }
        }
        if (pass_times_on() && c->slot >= 0) {   // this submission's passes
            int np = c->npass; uint64_t t[PASSQ * 2];
            if (c->frame != g_sf_frame) { pass_spike_flush(); g_sf_frame = c->frame; }
            if (np && vkGetQueryPoolResults(V.dev, g_pq, (uint32_t)(c->slot * PASSQ * 2), (uint32_t)np * 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                pthread_mutex_lock(&g_pacc_mu);
                for (int i = 0; i < np; i++) if (t[2 * i + 1] > t[2 * i]) { pass_spike_add((double)(t[2 * i + 1] - t[2 * i]) * V.props.limits.timestampPeriod / 1e6, &c->pmeta[i]); int f = (int)c->pmeta[i].fidx; g_pacc[f] += (double)(t[2 * i + 1] - t[2 * i]) * V.props.limits.timestampPeriod / 1e6; g_pcnt[f]++; g_plast[f] = c->pmeta[i]; if (f + 1 > g_pmax) g_pmax = f + 1; }
                pthread_mutex_unlock(&g_pacc_mu); }
        }
        uint64_t now = gpu_ticks();
        for (int i = 0; i < c->n; i++) {
            post_op *o = &c->ops[i];
            if (o->kind == 1) { if (o->mode == 1) *o->val += o->v; else *o->val = o->v; continue; }
            uint64_t ts = now, tq;
            if (o->q >= 0 && tend && vkGetQueryPoolResults(V.dev, g_cq, (uint32_t)o->q, 1, 8, &tq, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && tq <= tend) {
                uint64_t back = (uint64_t)((double)(tend - tq) * V.props.limits.timestampPeriod * 12 / 625); if (back < now) ts = now - back; }
            // render_cond: a timestamp report's counter field is 0, as on the GPU (gfx_vk_exec.c render_cond evaluates conditions on it)
            uint64_t rec[2] = {o->type == 0 || o->type == 0x10 ? (DM_GAME_RENDER_COND ? 0 : ts) : o->type == NVN_COUNTER_TYPE_SAMPLES_PASSED ? (1u << 20) : 0, ts}; memcpy((void *)(uintptr_t)o->addr, rec, sizeof rec);
        }
        pthread_mutex_lock(&g_cmu); g_ch = c->next; if (!g_ch) g_ct = NULL; pthread_mutex_unlock(&g_cmu);
        if (g_prereset > 0 && c->rslot >= 0) { vksub_t *s = &g_slot[c->rslot];   // its command buffers reset here (slot_recycle); the slot is not taken before g_done passes this fence
            if (s->fence == c->fence) { for (int i = 0; i < s->nmain_alloc; i++) vkResetCommandBuffer(s->mains[i], 0); for (int i = 0; i < s->nup_alloc; i++) vkResetCommandBuffer(s->ups[i], 0); } }
        pthread_mutex_lock(&g_done_mu); if (c->fence > g_done) __atomic_store_n(&g_done, c->fence, __ATOMIC_RELEASE); pthread_cond_broadcast(&g_done_cv); pthread_mutex_unlock(&g_done_mu);
        free(c->ops); free(c);
    }
    return NULL;
}
static void completion_start(void) { pthread_t t; if (pthread_create(&t, NULL, completion_main, NULL)) die("[vk] completion thread"); pthread_detach(t); }
uint64_t mtl_sub_commit(void) {
    vk_sparse_flush();
    { void vk_prof_end(void); vk_prof_end(); }
    vksub_t *s = cur();
    vk_end_pass_land();
    { void vk_pass_dump_group(void); vk_pass_dump_group(); }
    pools_readback_barrier(s->main);
    if (g_tsq) vkCmdWriteTimestamp(s->main, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_tsq, 2 * (uint32_t)g_cur + 1);
    vk_tex_jobs_wait(); parts_flush(s, 1);   // the parts the recorder ended go before this submission (a refused one sets cb_err)
    VkResult er = vkEndCommandBuffer(s->main); if (s->cb_err && er >= 0) er = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (er < 0) {   // the driver refused something recorded in it: logged with what the submission held, then it is dropped and the game goes on
        extern uint32_t g_sub_ops[64]; char ops[600]; int o = 0;
        for (int i = 0; i < 64 && o < (int)sizeof ops - 16; i++) if (g_sub_ops[i]) o += snprintf(ops + o, sizeof ops - (size_t)o, " %d:%u", i, g_sub_ops[i]);
        static int n; if (n++ < 3) VKLOG("[RED] vkEndCommandBuffer failed (%d): submission dropped; record ops (op:count)%s", er, ops);
        vk_bisect_result(0);
        if (s->nmain_sent) {   // parts already sent may still run: nothing more is submitted (the submission below only signals its fence)
            s->nmain_sent = s->nmain_used; s->up_used = 0; s->cb_err = 0; s->no_ts = 1; s->noq = 0; vk_ubd_land_drop();   // (noq: its queries may never run)
        } else {
            vkResetCommandPool(V.dev, s->pool, 0); VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            s->main = s->mains[0]; s->nmain_used = 1; s->cb_err = 0; s->no_ts = 1; s->noq = 0;   // no timestamps: the slot's queries still hold an older submission's
            if (s->nup_used > 1) { s->up = s->ups[0]; s->nup_used = 1; }
            VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++; s->up_used = 0; vk_ubd_land_drop();
            pools_readback_barrier(s->main);
            VKCHK(vkEndCommandBuffer(s->main));
        }
    }
    else vk_bisect_result(1);
    { extern uint32_t g_sub_ops[64]; memset(g_sub_ops, 0, sizeof g_sub_ops); }
    if (s->up_used) { vk_img_barrier_all(s->up); VKCHK(vkEndCommandBuffer(s->up)); }
    uint64_t f = ++g_fence;
    VkCommandBuffer cbs[1 + MAIN_CBS]; uint32_t ncb = 0; if (s->up_used) cbs[ncb++] = s->up; for (int i = s->nmain_sent; i < s->nmain_used; i++) cbs[ncb++] = s->mains[i];
    VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &f};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts, 0, NULL, NULL, ncb, cbs, 1, &g_timeline};
    VkFence fe = VK_NULL_HANDLE;
    if (!V.has_timeline) {   // the ring's fence for f: free once the completion thread has passed f - NFRING (already so: slot_recycle waited for f - NSLOT)
        if (f > NFRING) mtl_wait(f - NFRING, ~0ull);
        fe = g_fring[f % NFRING]; VKCHK(vkResetFences(V.dev, 1, &fe)); si.pNext = NULL; si.signalSemaphoreCount = 0;
    }
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vkQueueSubmit(V.q, 1, &si, fe); pthread_mutex_unlock(&g_vk_queue_mu); clock_gettime(CLOCK_MONOTONIC, &t1); g_ns_submit += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec));
    if (r) { void vk_crumbs_report(void); vk_crumbs_report(); die("[vk] vkQueueSubmit: %d (device lost?)", r); }
    s->fence = f;
    cpend *c = calloc(1, sizeof *c); c->fence = f; c->frame = __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED); c->n = s->npost; c->rslot = g_cur; c->slot = s->no_ts ? -1 : g_cur; s->no_ts = 0;
    c->npass = g_npass[g_cur]; memcpy(c->pmeta, g_pmeta[g_cur], sizeof(pass_meta) * (size_t)c->npass);
    if (s->npost) { c->ops = malloc(s->npost * sizeof *c->ops); memcpy(c->ops, s->post, s->npost * sizeof *c->ops); }
    pthread_mutex_lock(&g_cmu); if (g_ct) g_ct->next = c; else g_ch = c; g_ct = c; pthread_cond_signal(&g_ccv); pthread_mutex_unlock(&g_cmu);
    s->npost = 0; g_cur = -1;
    pthread_mutex_unlock(&g_sub_lock);
    return f;
}
uint64_t mtl_last_fence(void) { return g_fence; }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t ns = (uint64_t)dl.tv_nsec + (timeout_ns > 3600ull * 1000000000ull ? 3600ull * 1000000000ull : timeout_ns);
    dl.tv_sec += (time_t)(ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull);
    pthread_mutex_lock(&g_done_mu);
    while (g_done < fence) if (pthread_cond_timedwait(&g_done_cv, &g_done_mu, &dl)) break;
    int ok = g_done >= fence; pthread_mutex_unlock(&g_done_mu);
    return ok;
}
void mtl_finish(void) { mtl_wait(g_fence, ~0ull); }
void mtl_drain(void) { mtl_finish(); vk_pipeline_cache_save(); }
