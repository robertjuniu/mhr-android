// Synthetic Vulkan sparse-binding feasibility probe. No game, host state or external memory is used.
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <android/hardware_buffer.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ahb_bda_spv.h"
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #call, r); exit(1); } } while (0)
static VkDevice device;
static VkQueue queue;
static VkFence fence;
static VkCommandBuffer commands;
static VkCommandPool command_pool;
static VkPhysicalDeviceMemoryProperties memory_properties;
static uint32_t host_type(uint32_t bits) {
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags &
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return i;
    fputs("No compatible host-coherent sparse memory\n", stderr); exit(2);
}
static void wait_done(void) { CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull)); }
static void bind_sparse(VkBuffer buffer, VkSparseMemoryBind *binds, uint32_t count) {
    CHECK(vkResetFences(device, 1, &fence));
    VkSparseBufferMemoryBindInfo buffer_info = {buffer, count, binds};
    VkBindSparseInfo info = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 1, &buffer_info};
    CHECK(vkQueueBindSparse(queue, 1, &info, fence)); wait_done();
}
static void barrier(VkAccessFlags from, VkAccessFlags to, VkPipelineStageFlags dst) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, from, to};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, dst, 0, 1, &b, 0, NULL, 0, NULL);
}
static void copy_blocks(VkBuffer source, VkBuffer destination, VkDeviceSize block, int fill) {
    CHECK(vkResetCommandPool(device, command_pool, 0));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(commands, &begin));
    if (fill) {
        vkCmdFillBuffer(commands, source, 4 * block, block, 0x19a2b3c4u);
        barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    VkBufferCopy regions[2] = {{0, 0, block}, {4 * block, block, block}};
    vkCmdCopyBuffer(commands, source, destination, 2, regions);
    barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    CHECK(vkEndCommandBuffer(commands));
    CHECK(vkResetFences(device, 1, &fence));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &commands};
    CHECK(vkQueueSubmit(queue, 1, &submit, fence)); wait_done();
}
static void ahb_address_test(void) {
    AHardwareBuffer_Desc desc = {16384, 1, 1, AHARDWAREBUFFER_FORMAT_BLOB,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER};
    AHardwareBuffer *ahb; assert(AHardwareBuffer_allocate(&desc, &ahb) == 0);
    uint32_t *cpu; assert(AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, (void **)&cpu) == 0);
    for (unsigned i = 0; i < 4096; i++) cpu[i] = i * 17 + 9;
    assert(AHardwareBuffer_unlock(ahb, NULL) == 0);
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahb = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)vkGetDeviceProcAddr(device, "vkGetAndroidHardwareBufferPropertiesANDROID");
    assert(get_ahb);
    VkAndroidHardwareBufferPropertiesANDROID props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    CHECK(get_ahb(device, ahb, &props));
    VkExternalMemoryBufferCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external, 0, 16384,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer; CHECK(vkCreateBuffer(device, &info, NULL, &buffer));
    VkMemoryRequirements requirements; vkGetBufferMemoryRequirements(device, buffer, &requirements);
    uint32_t bits = requirements.memoryTypeBits & props.memoryTypeBits, type = 0;
    assert(bits); while (!(bits & (1u << type))) type++;
    printf("AHB memoryTypeBits=%#x bufferTypeBits=%#x selected=%u allocation=%llu\n", props.memoryTypeBits,
        requirements.memoryTypeBits, type, (unsigned long long)props.allocationSize);
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, buffer};
    VkMemoryAllocateFlagsInfo address_flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &dedicated, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkImportAndroidHardwareBufferInfoANDROID import = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, &address_flags, ahb};
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, props.allocationSize, type};
    VkDeviceMemory memory; CHECK(vkAllocateMemory(device, &allocate, NULL, &memory));
    CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    VkBufferDeviceAddressInfo address_info = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buffer};
    uint64_t address = vkGetBufferDeviceAddress(device, &address_info); assert(address);
    VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof ahb_bda_spv, ahb_bda_spv};
    VkShaderModule shader; CHECK(vkCreateShaderModule(device, &sm, NULL, &shader));
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &range};
    VkPipelineLayout layout; CHECK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkComputePipelineCreateInfo pipeline_info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline_info.layout = layout;
    pipeline_info.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main"};
    VkPipeline pipeline; CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));
    CHECK(vkResetCommandPool(device, command_pool, 0));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CHECK(vkBeginCommandBuffer(commands, &begin));
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &address);
    vkCmdDispatch(commands, 16, 1, 1);
    VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(commands)); CHECK(vkResetFences(device, 1, &fence));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &commands};
    CHECK(vkQueueSubmit(queue, 1, &submit, fence)); wait_done();
    assert(AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, (void **)&cpu) == 0);
    for (unsigned i = 0; i < 4096; i++) assert(cpu[i] == ((i * 17 + 9) ^ (i < 1024 ? 0x29a4c713u : 0)));
    assert(AHardwareBuffer_unlock(ahb, NULL) == 0);
    puts("PASS imported AHardwareBuffer supports shader device-address reads/writes with every byte checked");
    vkDestroyPipeline(device, pipeline, NULL); vkDestroyPipelineLayout(device, layout, NULL); vkDestroyShaderModule(device, shader, NULL);
    vkDestroyBuffer(device, buffer, NULL); vkFreeMemory(device, memory, NULL); AHardwareBuffer_release(ahb);
}
int main(int argc, char **argv) {
    (void)argv;
    setbuf(stdout, NULL);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "nx2a-sparse-feasibility", 1, NULL, 0, VK_API_VERSION_1_2};
    VkInstanceCreateInfo instance_info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    VkInstance instance; CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t count = 0; CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL)); assert(count);
    VkPhysicalDevice *physical = calloc(count, sizeof *physical); assert(physical);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, physical));
    VkPhysicalDevice pd = physical[0]; free(physical);
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    VkPhysicalDeviceFeatures features; vkGetPhysicalDeviceFeatures(pd, &features);
    VkPhysicalDeviceBufferDeviceAddressFeatures address_features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceFeatures2 all_features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &address_features};
    vkGetPhysicalDeviceFeatures2(pd, &all_features);
    printf("DEVICE %s driver=%#x sparseBinding=%u sparseResidencyBuffer=%u sparseResidencyAliased=%u addressSpace=%llu\n",
        props.deviceName, props.driverVersion, features.sparseBinding, features.sparseResidencyBuffer,
        features.sparseResidencyAliased, (unsigned long long)props.limits.sparseAddressSpaceSize);
    if (!features.sparseBinding || !features.sparseResidencyBuffer) return 2;
    vkGetPhysicalDeviceMemoryProperties(pd, &memory_properties);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof *families); assert(families);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, families);
    uint32_t family = 0;
    while (family < count && (families[family].queueFlags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) !=
           (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT)) family++;
    assert(family < count); free(families);
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &priority};
    VkPhysicalDeviceFeatures enable = {.shaderInt64 = features.shaderInt64, .sparseBinding = VK_TRUE, .sparseResidencyBuffer = VK_TRUE};
    const char *extensions[] = {VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME};
    address_features.bufferDeviceAddressCaptureReplay = address_features.bufferDeviceAddressMultiDevice = VK_FALSE;
    assert(address_features.bufferDeviceAddress && features.shaderInt64);
    VkDeviceCreateInfo device_info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &address_features, 0, 1, &queue_info, 0, NULL, 1, extensions, &enable};
    CHECK(vkCreateDevice(pd, &device_info, NULL, &device)); vkGetDeviceQueue(device, family, 0, &queue);
    VkBufferCreateInfo buffer_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL,
        VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT, 64ull << 30,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer large = VK_NULL_HANDLE;
    if (argc == 1) {
        VkResult large_result = vkCreateBuffer(device, &buffer_info, NULL, &large);
        printf("RESERVATION_64_GIB result=%d\n", large_result);
        if (large_result == VK_SUCCESS) vkDestroyBuffer(device, large, NULL);
    }
    buffer_info.size = 64u << 20;
    VkBuffer sparse; CHECK(vkCreateBuffer(device, &buffer_info, NULL, &sparse));
    VkMemoryRequirements requirements; vkGetBufferMemoryRequirements(device, sparse, &requirements);
    VkDeviceSize block = requirements.alignment; assert(block && 5 * block <= buffer_info.size);
    printf("SPARSE_BLOCK alignment=%llu memoryTypeBits=%#x nvn4k_direct=%u\n", (unsigned long long)block,
        requirements.memoryTypeBits, block <= 4096 && 4096 % block == 0);
    VkMemoryAllocateInfo allocation = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, 2 * block, host_type(requirements.memoryTypeBits)};
    VkDeviceMemory backing; CHECK(vkAllocateMemory(device, &allocation, NULL, &backing));
    uint8_t *bytes; CHECK(vkMapMemory(device, backing, 0, VK_WHOLE_SIZE, 0, (void **)&bytes));
    for (VkDeviceSize i = 0; i < 2 * block; i++) bytes[i] = (uint8_t)(i * 13 + i / block * 71);
    buffer_info.flags = 0; buffer_info.size = 2 * block;
    VkBuffer destination; CHECK(vkCreateBuffer(device, &buffer_info, NULL, &destination));
    vkGetBufferMemoryRequirements(device, destination, &requirements);
    allocation.allocationSize = requirements.size; allocation.memoryTypeIndex = host_type(requirements.memoryTypeBits);
    VkDeviceMemory destination_memory; CHECK(vkAllocateMemory(device, &allocation, NULL, &destination_memory));
    CHECK(vkBindBufferMemory(device, destination, destination_memory, 0));
    uint8_t *actual; CHECK(vkMapMemory(device, destination_memory, 0, VK_WHOLE_SIZE, 0, (void **)&actual));
    VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkCommandPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, family};
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &command_pool));
    VkCommandBufferAllocateInfo cb_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, command_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(device, &cb_info, &commands));
    VkSparseMemoryBind binds[2] = {{0, block, backing, 0, 0}, {4 * block, block, backing, block, 0}};
    bind_sparse(sparse, binds, 2); copy_blocks(sparse, destination, block, 0);
    assert(!memcmp(actual, bytes, 2 * block)); puts("PASS non-contiguous resident blocks preserve every byte; holes are never accessed");
    bytes[7] ^= 0x65; copy_blocks(sparse, destination, block, 1);
    assert(!memcmp(actual, bytes, 2 * block));
    for (VkDeviceSize i = block; i < 2 * block; i += 4) assert(*(uint32_t *)(bytes + i) == 0x19a2b3c4u);
    puts("PASS CPU updates and GPU writes share the sparse backing without materialization copies");
    binds[0].memory = binds[1].memory = VK_NULL_HANDLE; bind_sparse(sparse, binds, 2);
    binds[0].memory = binds[1].memory = backing; binds[0].memoryOffset = block; binds[1].memoryOffset = 0;
    bind_sparse(sparse, binds, 2); copy_blocks(sparse, destination, block, 0);
    assert(!memcmp(actual, bytes + block, block) && !memcmp(actual + block, bytes, block));
    puts("PASS unmap and remap exchange physical blocks with exact GPU bytes");
    ahb_address_test();
    CHECK(vkDeviceWaitIdle(device));
    vkDestroyCommandPool(device, command_pool, NULL); vkDestroyFence(device, fence, NULL);
    vkDestroyBuffer(device, sparse, NULL); vkDestroyBuffer(device, destination, NULL);
    vkUnmapMemory(device, backing); vkUnmapMemory(device, destination_memory);
    vkFreeMemory(device, backing, NULL); vkFreeMemory(device, destination_memory, NULL);
    vkDestroyDevice(device, NULL); vkDestroyInstance(instance, NULL);
    puts("ALL NATIVE SPARSE FEASIBILITY TESTS PASSED"); return 0;
}
