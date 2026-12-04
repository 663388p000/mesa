#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#include "wrapper_private.h"
#include "wrapper_log.h"
#include "spirv_patcher.hpp"
#include "wrapper_entrypoints.h"
#include "wrapper_trampolines.h"
#include "vk_alloc.h"
#include "vk_common_entrypoints.h"
#include "vk_device.h"
#include "vk_dispatch_table.h"
#include "vk_extensions.h"
#include "vk_queue.h"
#include "vk_util.h"
#include "util/list.h"
#include "util/simple_mtx.h"

const struct vk_device_extension_table wrapper_device_extensions =
{
   .KHR_swapchain = true,
   .EXT_swapchain_maintenance1 = true,
   .KHR_swapchain_mutable_format = true,
#ifdef VK_USE_PLATFORM_DISPLAY_KHR
   .EXT_display_control = true,
#endif
   .KHR_present_id = true,
   .KHR_present_wait = true,
   .KHR_incremental_present = true,
};

const struct vk_device_extension_table wrapper_filter_extensions =
{
   .EXT_hdr_metadata = true,
   .GOOGLE_display_timing = true,
   .KHR_shared_presentable_image = true,
   .EXT_image_compression_control_swapchain = true,
   /* Intentionally do not expose DRM modifier support. */
   .EXT_image_drm_format_modifier = true,
};

static bool
wrapper_append_extension(uint32_t *count, const char **extensions,
                         const char *name)
{
   for (uint32_t i = 0; i < *count; i++) {
      if (strcmp(extensions[i], name) == 0)
         return true;
   }

   if (*count >= VK_DEVICE_EXTENSION_COUNT)
      return false;

   extensions[(*count)++] = name;
   return true;
}

/*
 * Keep application-requested and wrapper-required extensions independent.
 * vkCreateDevice accepts one array, so they are merged only into a temporary
 * driver-facing list immediately before the driver call.
 */
static bool
wrapper_collect_app_extensions(const struct wrapper_device *device,
                               uint32_t *count,
                               const char **extensions)
{
   for (uint32_t idx = 0; idx < VK_DEVICE_EXTENSION_COUNT; idx++) {
      if (!device->vk.enabled_extensions.extensions[idx])
         continue;
      if (!device->physical->base_supported_extensions.extensions[idx])
         continue;
      if (wrapper_device_extensions.extensions[idx])
         continue;
      if (wrapper_filter_extensions.extensions[idx])
         continue;

      if (!wrapper_append_extension(count, extensions,
                                    vk_device_extensions[idx].extensionName))
         return false;
   }

   return true;
}

static bool
wrapper_collect_required_extensions(const struct vk_device *device,
                                    uint32_t *count,
                                    const char **extensions)
{
#define REQUIRED_EXTENSION(name) \
   do { \
      if (device->physical->supported_extensions.name && \
          !wrapper_append_extension(count, extensions, "VK_" #name)) \
         return false; \
   } while (0)
         
   REQUIRED_EXTENSION(KHR_external_fence);
   REQUIRED_EXTENSION(KHR_external_semaphore);
   REQUIRED_EXTENSION(KHR_external_memory);
   REQUIRED_EXTENSION(KHR_external_fence_fd);
   REQUIRED_EXTENSION(KHR_external_semaphore_fd);
   REQUIRED_EXTENSION(KHR_external_memory_fd);
   REQUIRED_EXTENSION(KHR_dedicated_allocation);
   REQUIRED_EXTENSION(EXT_queue_family_foreign);
   REQUIRED_EXTENSION(KHR_maintenance1);
   /* maintenance2 and image_format_list are not wrapper requirements.
    * Forward them only when the application requests them.
    */
   REQUIRED_EXTENSION(KHR_swapchain);
   REQUIRED_EXTENSION(KHR_timeline_semaphore);
   REQUIRED_EXTENSION(EXT_external_memory_host);
   REQUIRED_EXTENSION(EXT_external_memory_dma_buf);
   REQUIRED_EXTENSION(ANDROID_external_memory_android_hardware_buffer);
#undef REQUIRED_EXTENSION

   return true;
}

static bool
wrapper_merge_driver_extensions(uint32_t app_count,
                                const char **app_extensions,
                                uint32_t wrapper_count,
                                const char **wrapper_extensions,
                                uint32_t *driver_count,
                                const char **driver_extensions)
{
   *driver_count = 0;

   for (uint32_t i = 0; i < app_count; i++) {
      if (!wrapper_append_extension(driver_count, driver_extensions,
                                    app_extensions[i]))
         return false;
   }

   for (uint32_t i = 0; i < wrapper_count; i++) {
      if (!wrapper_append_extension(driver_count, driver_extensions,
                                    wrapper_extensions[i]))
         return false;
   }

   return true;
}

static VkResult
wrapper_create_device_queue(struct wrapper_device *device,
                            const VkDeviceCreateInfo* pCreateInfo)
{
   const VkDeviceQueueCreateInfo *create_info;
   struct wrapper_queue *queue;
   VkResult result;

   for (int i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      create_info = &pCreateInfo->pQueueCreateInfos[i];
      for (int j = 0; j < create_info->queueCount; j++) {
         queue = vk_zalloc(&device->vk.alloc, sizeof(*queue), 8,
                           VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
         if (!queue)
            return VK_ERROR_OUT_OF_HOST_MEMORY;

         if (create_info->flags) {
            device->dispatch_table.GetDeviceQueue2(
               device->dispatch_handle,
               &(VkDeviceQueueInfo2) {
                  .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2,
                  .flags = create_info->flags,
                  .queueFamilyIndex = create_info->queueFamilyIndex,
                  .queueIndex = j,
               },
               &queue->dispatch_handle);;
         } else {
            device->dispatch_table.GetDeviceQueue(
               device->dispatch_handle, create_info->queueFamilyIndex,
               j, &queue->dispatch_handle);
         }
         queue->device = device;

         result = vk_queue_init(&queue->vk, &device->vk, create_info, j);
         if (result != VK_SUCCESS) {
            vk_free(&device->vk.alloc, queue);
            return result;
         }
      }
   }

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateDevice(VkPhysicalDevice physicalDevice,
                     const VkDeviceCreateInfo* pCreateInfo,
                     const VkAllocationCallbacks* pAllocator,
                     VkDevice* pDevice)
{
   VK_FROM_HANDLE(wrapper_physical_device, physical_device, physicalDevice);
   const char *app_enabled_extensions[VK_DEVICE_EXTENSION_COUNT];
   const char *wrapper_required_extensions[VK_DEVICE_EXTENSION_COUNT];
   const char *driver_enabled_extensions[VK_DEVICE_EXTENSION_COUNT];
   uint32_t app_extension_count = 0;
   uint32_t wrapper_extension_count = 0;
   uint32_t driver_extension_count = 0;
   VkDeviceCreateInfo wrapper_create_info = *pCreateInfo;
   struct vk_device_dispatch_table dispatch_table;
   struct wrapper_device *device;
   VkPhysicalDeviceFeatures *pdf = NULL;
   VkPhysicalDeviceFeatures2 *pdf2 = NULL;
   VkPhysicalDeviceFeatures enabled_features_copy;
   VkPhysicalDeviceFeatures2 enabled_features2_copy;
   VkResult result;

   device = vk_zalloc2(&physical_device->instance->vk.alloc, pAllocator,
                       sizeof(*device), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device)
      return vk_error(physical_device, VK_ERROR_OUT_OF_HOST_MEMORY);

   list_inithead(&device->command_buffer_list);
   list_inithead(&device->device_memory_list);
   
   simple_mtx_init(&device->resource_mutex, mtx_plain);
   device->physical = physical_device;

   vk_device_dispatch_table_from_entrypoints(
      &dispatch_table, &wrapper_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(
      &dispatch_table, &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(
      &dispatch_table, &wrapper_device_trampolines, false);

   result = vk_device_init(&device->vk, &physical_device->vk,
                           &dispatch_table, pCreateInfo, pAllocator);

   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to init Vulkan device, res %d", result);
      vk_free2(&physical_device->instance->vk.alloc, pAllocator,
               device);
      return vk_error(physical_device, result);
   }

   result = wrapper_emu_init_device(device);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to initialize feature emulation, res %d", result);
      wrapper_DestroyDevice(wrapper_device_to_handle(device), &device->vk.alloc);
      return vk_error(physical_device, result);
   }

   device->emu_gs = device->vk.enabled_features.geometryShader;
   device->emu_gs_point_size =
      device->vk.enabled_features.shaderTessellationAndGeometryPointSize;
   device->emu_depth_clip =
      device->vk.enabled_extensions.EXT_depth_clip_enable &&
      device->vk.enabled_features.depthClipEnable;

   if (!wrapper_collect_app_extensions(device, &app_extension_count,
                                       app_enabled_extensions) ||
       !wrapper_collect_required_extensions(&device->vk, &wrapper_extension_count,
                                            wrapper_required_extensions) ||
       !wrapper_merge_driver_extensions(app_extension_count,
                                         app_enabled_extensions,
                                         wrapper_extension_count,
                                         wrapper_required_extensions,
                                         &driver_extension_count,
                                         driver_enabled_extensions)) {
      WRAPPER_LOG(error, "Device extension list exceeds VK_DEVICE_EXTENSION_COUNT");
      wrapper_DestroyDevice(wrapper_device_to_handle(device), &device->vk.alloc);
      return vk_error(physical_device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   wrapper_create_info.enabledExtensionCount = driver_extension_count;
   wrapper_create_info.ppEnabledExtensionNames = driver_enabled_extensions;
   
   if (pCreateInfo->pEnabledFeatures) {
      enabled_features_copy = *pCreateInfo->pEnabledFeatures;
      wrapper_create_info.pEnabledFeatures = &enabled_features_copy;
      pdf = &enabled_features_copy;
   }

   /* Features2 is commonly the first pNext node. Copy it locally before
    * masking driver-unsupported core features; never write into app memory.
    * If it is nested behind another structure, leave the original chain intact.
    */
   if (wrapper_create_info.pNext &&
       ((const VkBaseInStructure *)wrapper_create_info.pNext)->sType ==
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
      enabled_features2_copy =
         *(const VkPhysicalDeviceFeatures2 *)wrapper_create_info.pNext;
      wrapper_create_info.pNext = &enabled_features2_copy;
      pdf2 = &enabled_features2_copy;
   }

#define DISABLE_FEATURE(f) \
   do { \
      if (pdf && pdf->f) \
         pdf->f &= physical_device->base_supported_features.f; \
      if (pdf2 && pdf2->features.f) \
         pdf2->features.f &= physical_device->base_supported_features.f; \
   } while (0)

   DISABLE_FEATURE(textureCompressionBC);
   DISABLE_FEATURE(multiViewport);
   DISABLE_FEATURE(depthClamp);
   DISABLE_FEATURE(depthBiasClamp);
   DISABLE_FEATURE(fillModeNonSolid);
   DISABLE_FEATURE(shaderClipDistance);
   DISABLE_FEATURE(shaderCullDistance);
   DISABLE_FEATURE(dualSrcBlend);
   DISABLE_FEATURE(multiDrawIndirect);

#undef DISABLE_FEATURE

   if (WRAPPER_LOG_LEVEL(info)) {
      WRAPPER_LOG(info, "Application requested %u device extensions; wrapper requires %u",
                  app_extension_count, wrapper_extension_count);
      for (uint32_t i = 0; i < driver_extension_count; i++) {
         WRAPPER_LOG(info, "Enabling device extension %s",
                     driver_enabled_extensions[i]);
      }
   }

   /* Keep the application's pNext chain untouched. In particular, never
    * retry with pNext = NULL: doing so silently drops requested features and
    * extension structures while the wrapper still believes they were enabled.
    */
   result = physical_device->dispatch_table.CreateDevice(
      physical_device->dispatch_handle, &wrapper_create_info,
      pAllocator, &device->dispatch_handle);

   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed driver createDevice, res %d", result);
      wrapper_DestroyDevice(wrapper_device_to_handle(device),
                            &device->vk.alloc);
      return vk_error(physical_device, result);
   }

   void *gdpa = physical_device->instance->dispatch_table.GetInstanceProcAddr(
      physical_device->instance->dispatch_handle, "vkGetDeviceProcAddr");
   vk_device_dispatch_table_load(&device->dispatch_table, gdpa,
                                 device->dispatch_handle);

   result = wrapper_create_device_queue(device, pCreateInfo);
   if (result != VK_SUCCESS) {
      wrapper_DestroyDevice(wrapper_device_to_handle(device),
                            &device->vk.alloc);
      return vk_error(physical_device, result);
   }

   if (!physical_device->vk.supported_features.memoryMapPlaced) {
      device->vk.dispatch_table.AllocateMemory =
         wrapper_device_trampolines.AllocateMemory;
      device->vk.dispatch_table.MapMemory2 =
         wrapper_device_trampolines.MapMemory2;
      device->vk.dispatch_table.UnmapMemory =
         wrapper_device_trampolines.UnmapMemory;
      device->vk.dispatch_table.UnmapMemory2 =
         wrapper_device_trampolines.UnmapMemory2;
      device->vk.dispatch_table.FreeMemory =
         wrapper_device_trampolines.FreeMemory;
   }

   *pDevice = wrapper_device_to_handle(device);

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateBuffer(VkDevice _device, const VkBufferCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.CreateBuffer(device->dispatch_handle,
                                               pCreateInfo, pAllocator, pBuffer);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_BindBufferMemory(VkDevice _device, VkBuffer buffer,
                         VkDeviceMemory memory, VkDeviceSize memoryOffset)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.BindBufferMemory(device->dispatch_handle,
                                                   buffer, memory, memoryOffset);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyBuffer(VkDevice _device, VkBuffer buffer,
                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   device->dispatch_table.DestroyBuffer(device->dispatch_handle, buffer, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateImage(VkDevice _device, const VkImageCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.CreateImage(device->dispatch_handle,
                                              pCreateInfo, pAllocator, pImage);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateImageView(VkDevice _device, const VkImageViewCreateInfo *pCreateInfo,
                        const VkAllocationCallbacks *pAllocator, VkImageView *pView)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.CreateImageView(device->dispatch_handle,
                                                  pCreateInfo, pAllocator, pView);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyImage(VkDevice _device, VkImage image,
                     const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   device->dispatch_table.DestroyImage(device->dispatch_handle, image, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_GetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex,
                       uint32_t queueIndex, VkQueue* pQueue) {
   vk_common_GetDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_GetDeviceQueue2(VkDevice _device, const VkDeviceQueueInfo2* pQueueInfo,
                        VkQueue* pQueue) {
   VK_FROM_HANDLE(vk_device, device, _device);

   struct vk_queue *queue = NULL;
   vk_foreach_queue(iter, device) {
      if (iter->queue_family_index == pQueueInfo->queueFamilyIndex &&
          iter->index_in_family == pQueueInfo->queueIndex &&
          iter->flags == pQueueInfo->flags) {
         queue = iter;
         break;
      }
   }

   *pQueue = queue ? vk_queue_to_handle(queue) : VK_NULL_HANDLE;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
wrapper_GetDeviceProcAddr(VkDevice _device, const char* pName) {
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return vk_device_get_proc_addr(&device->vk, pName);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_QueueSubmit(VkQueue _queue, uint32_t submitCount,
                    const VkSubmitInfo* pSubmits, VkFence fence)
{
   VK_FROM_HANDLE(wrapper_queue, queue, _queue);
   VkSubmitInfo *wrapper_submits;
   VkResult result;

   if (submitCount == 0)
      return queue->device->dispatch_table.QueueSubmit(
         queue->dispatch_handle, submitCount, pSubmits, fence);

   wrapper_submits = calloc(submitCount, sizeof(*wrapper_submits));
   if (!wrapper_submits)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   for (uint32_t i = 0; i < submitCount; i++) {
      const VkSubmitInfo *submit_info = &pSubmits[i];
      wrapper_submits[i] = *submit_info;
      wrapper_submits[i].pCommandBuffers = NULL;

      if (submit_info->commandBufferCount == 0)
         continue;

      VkCommandBuffer *command_buffers = calloc(
         submit_info->commandBufferCount, sizeof(*command_buffers));
      if (!command_buffers) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto cleanup;
      }

      for (uint32_t j = 0; j < submit_info->commandBufferCount; j++) {
         VK_FROM_HANDLE(wrapper_command_buffer, wcb,
                        submit_info->pCommandBuffers[j]);
         command_buffers[j] = wcb->dispatch_handle;
      }

      wrapper_submits[i].pCommandBuffers = command_buffers;
   }

   result = queue->device->dispatch_table.QueueSubmit(
      queue->dispatch_handle, submitCount, wrapper_submits, fence);

cleanup:
   for (uint32_t i = 0; i < submitCount; i++)
      free((void *)wrapper_submits[i].pCommandBuffers);
   free(wrapper_submits);
   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_QueueSubmit2(VkQueue _queue, uint32_t submitCount,
                     const VkSubmitInfo2* pSubmits, VkFence fence)
{
   VK_FROM_HANDLE(wrapper_queue, queue, _queue);
   VkSubmitInfo2 *wrapper_submits;
   VkResult result;

   if (submitCount == 0)
      return queue->device->dispatch_table.QueueSubmit2(
         queue->dispatch_handle, submitCount, pSubmits, fence);

   wrapper_submits = calloc(submitCount, sizeof(*wrapper_submits));
   if (!wrapper_submits)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   for (uint32_t i = 0; i < submitCount; i++) {
      const VkSubmitInfo2 *submit_info = &pSubmits[i];
      wrapper_submits[i] = *submit_info;
      wrapper_submits[i].pCommandBufferInfos = NULL;

      if (submit_info->commandBufferInfoCount == 0)
         continue;

      VkCommandBufferSubmitInfo *command_buffers = calloc(
         submit_info->commandBufferInfoCount, sizeof(*command_buffers));
      if (!command_buffers) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto cleanup;
      }

      for (uint32_t j = 0; j < submit_info->commandBufferInfoCount; j++) {
         VK_FROM_HANDLE(wrapper_command_buffer, wcb,
                        submit_info->pCommandBufferInfos[j].commandBuffer);
         command_buffers[j] = submit_info->pCommandBufferInfos[j];
         command_buffers[j].commandBuffer = wcb->dispatch_handle;
      }

      wrapper_submits[i].pCommandBufferInfos = command_buffers;
   }

   result = queue->device->dispatch_table.QueueSubmit2(
      queue->dispatch_handle, submitCount, wrapper_submits, fence);

cleanup:
   for (uint32_t i = 0; i < submitCount; i++)
      free((void *)wrapper_submits[i].pCommandBufferInfos);
   free(wrapper_submits);
   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateFence(VkDevice _device, const VkFenceCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator, VkFence *pFence)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.CreateFence(device->dispatch_handle,
                                              pCreateInfo, pAllocator, pFence);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_WaitForFences(VkDevice _device, uint32_t fenceCount,
                      const VkFence *pFences, VkBool32 waitAll, uint64_t timeout)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   return device->dispatch_table.WaitForFences(device->dispatch_handle,
                                                fenceCount, pFences, waitAll, timeout);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyFence(VkDevice _device, VkFence fence,
                     const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   device->dispatch_table.DestroyFence(device->dispatch_handle, fence, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_CmdExecuteCommands(VkCommandBuffer commandBuffer,
                           uint32_t commandBufferCount,
                           const VkCommandBuffer* pCommandBuffers)
{
   VK_FROM_HANDLE(wrapper_command_buffer, wcb, commandBuffer);
   VkCommandBuffer command_buffers[commandBufferCount];

   for (int i = 0; i < commandBufferCount; i++) {
      command_buffers[i] =
         wrapper_command_buffer_from_handle(pCommandBuffers[i])->dispatch_handle;
   }
   wcb->device->dispatch_table.CmdExecuteCommands(
      wcb->dispatch_handle, commandBufferCount, command_buffers);
}

void
wrapper_shader_driver_patch(const struct wrapper_device *device,
                            uint32_t *code, size_t *size_bytes)
{
   static int no_remove_clip_distance = -1;
   static int no_patch_opconstcomp = -1;

   if (device->physical->driver_properties.driverID != VK_DRIVER_ID_ARM_PROPRIETARY)
      return;

   if (no_remove_clip_distance == -1)
      no_remove_clip_distance = getenv("WRAPPER_NO_REMOVE_CLIP_DISTANCE") &&
                                atoi(getenv("WRAPPER_NO_REMOVE_CLIP_DISTANCE"));
   if (no_patch_opconstcomp == -1)
      no_patch_opconstcomp = getenv("WRAPPER_NO_PATCH_OPCONSTCOMP") &&
                             atoi(getenv("WRAPPER_NO_PATCH_OPCONSTCOMP"));

   if (!no_patch_opconstcomp)
      patch_OpConstantComposite_to_OpSpecConstantComposite(code, (uint32_t)*size_bytes);
   if (!no_remove_clip_distance)
      remove_ClipDistance_CullDistance(code, size_bytes);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateShaderModule(VkDevice _device,
                           const VkShaderModuleCreateInfo *pCreateInfo,
                           const VkAllocationCallbacks *pAllocator,
                           VkShaderModule *pShaderModule)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   VkShaderModuleCreateInfo create_info = *pCreateInfo;
   uint32_t *code = malloc(pCreateInfo->codeSize);
   VkResult result;

   if (!code)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   memcpy(code, pCreateInfo->pCode, pCreateInfo->codeSize);
   size_t code_size = pCreateInfo->codeSize;
   wrapper_shader_driver_patch(device, code, &code_size);

   wrapper_emu_fixup_module(device, &code, &code_size);
   create_info.codeSize = code_size;
   create_info.pCode = code;

   if (WRAPPER_LOG_LEVEL(shader))
      dump_shader_code(create_info.pCode, create_info.codeSize);

   result = device->dispatch_table.CreateShaderModule(
      device->dispatch_handle, &create_info, pAllocator, pShaderModule);

   free(code);
   if (result == VK_SUCCESS)
      wrapper_emu_add_shader(device, *pShaderModule,
                             pCreateInfo->pCode, pCreateInfo->codeSize);

   return result;
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyShaderModule(VkDevice _device, VkShaderModule shaderModule,
                            const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   wrapper_emu_remove_shader(device, shaderModule);
   device->dispatch_table.DestroyShaderModule(device->dispatch_handle,
                                               shaderModule, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_CreateGraphicsPipelines(VkDevice _device, VkPipelineCache pipelineCache,
                                uint32_t createInfoCount,
                                const VkGraphicsPipelineCreateInfo *pCreateInfos,
                                const VkAllocationCallbacks *pAllocator,
                                VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   struct wrapper_emu_rewrite rewrite;
   const VkGraphicsPipelineCreateInfo *infos =
      wrapper_emu_rewrite_graphics(device, createInfoCount, pCreateInfos, &rewrite);

   VkResult result = device->dispatch_table.CreateGraphicsPipelines(
      device->dispatch_handle, pipelineCache, createInfoCount, infos,
      pAllocator, pPipelines);

   wrapper_emu_rewrite_free(device, &rewrite);
   return result;
}

static VkResult
wrapper_command_buffer_create(struct wrapper_device *device,
                              VkCommandPool pool,
                              VkCommandBuffer dispatch_handle,
                              VkCommandBuffer *pCommandBuffers) {
   struct wrapper_command_buffer *wcb;
   wcb = vk_object_zalloc(&device->vk, &device->vk.alloc,
                          sizeof(struct wrapper_command_buffer),
                          VK_OBJECT_TYPE_COMMAND_BUFFER);
   if (!wcb)
      return vk_error(&device->vk, VK_ERROR_OUT_OF_HOST_MEMORY);

   wcb->device = device;
   wcb->pool = pool;
   wcb->dispatch_handle = dispatch_handle;
   list_add(&wcb->link, &device->command_buffer_list);

   *pCommandBuffers = wrapper_command_buffer_to_handle(wcb);

   return VK_SUCCESS;
}

static void
wrapper_command_buffer_destroy(struct wrapper_device *device,
                               struct wrapper_command_buffer *wcb) {
   if (wcb == NULL)
      return;

   device->dispatch_table.FreeCommandBuffers(
      device->dispatch_handle, wcb->pool, 1, &wcb->dispatch_handle);

   list_del(&wcb->link);
   vk_object_free(&device->vk, &device->vk.alloc, wcb);
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_AllocateCommandBuffers(VkDevice _device,
                               const VkCommandBufferAllocateInfo* pAllocateInfo,
                               VkCommandBuffer* pCommandBuffers)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);
   VkResult result;
   uint32_t i;
   
   result = device->dispatch_table.AllocateCommandBuffers(
      device->dispatch_handle, pAllocateInfo, pCommandBuffers);
   if (result != VK_SUCCESS)
      return result;

   simple_mtx_lock(&device->resource_mutex);

   for (i = 0; i < pAllocateInfo->commandBufferCount; i++) {
      result = wrapper_command_buffer_create(
         device, pAllocateInfo->commandPool, pCommandBuffers[i],
         pCommandBuffers + i);
      if (result != VK_SUCCESS)
         break;
   }

   if (result != VK_SUCCESS) {
      for (int q = 0; q < i; q++) {
         VK_FROM_HANDLE(wrapper_command_buffer, wcb, pCommandBuffers[q]);
         wrapper_command_buffer_destroy(device, wcb);
      }

      device->dispatch_table.FreeCommandBuffers(
         device->dispatch_handle, pAllocateInfo->commandPool,
         pAllocateInfo->commandBufferCount - i, pCommandBuffers + i);
      
      for (i = 0; i < pAllocateInfo->commandBufferCount; i++) {
         pCommandBuffers[i] = VK_NULL_HANDLE;
      }
   }

   simple_mtx_unlock(&device->resource_mutex);

   return result;
}

VKAPI_ATTR void VKAPI_CALL
wrapper_CmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer,
                             VkImage dstImage, VkImageLayout dstLayout,
                             uint32_t regionCount, const VkBufferImageCopy *pRegions)
{
   VK_FROM_HANDLE(wrapper_command_buffer, wcb, commandBuffer);
   wcb->device->dispatch_table.CmdCopyBufferToImage(wcb->dispatch_handle,
      srcBuffer, dstImage, dstLayout, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_FreeCommandBuffers(VkDevice _device,
                           VkCommandPool commandPool,
                           uint32_t commandBufferCount,
                           const VkCommandBuffer* pCommandBuffers)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);

   simple_mtx_lock(&device->resource_mutex);

   for (int i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(wrapper_command_buffer, wcb, pCommandBuffers[i]);
      wrapper_command_buffer_destroy(device, wcb);
   }

   simple_mtx_unlock(&device->resource_mutex);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyCommandPool(VkDevice _device, VkCommandPool commandPool,
                           const VkAllocationCallbacks* pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);

   simple_mtx_lock(&device->resource_mutex);

   list_for_each_entry_safe(struct wrapper_command_buffer, wcb,
                            &device->command_buffer_list, link) {
      if (wcb->pool == commandPool) {
         wrapper_command_buffer_destroy(device, wcb);
      }
   }

   simple_mtx_unlock(&device->resource_mutex);

   device->dispatch_table.DestroyCommandPool(device->dispatch_handle,
                                             commandPool, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_DestroyDevice(VkDevice _device, const VkAllocationCallbacks* pAllocator)
{
   VK_FROM_HANDLE(wrapper_device, device, _device);

   simple_mtx_lock(&device->resource_mutex);

   list_for_each_entry_safe(struct wrapper_command_buffer, wcb,
                            &device->command_buffer_list, link) {
      wrapper_command_buffer_destroy(device, wcb);
   }
   list_for_each_entry_safe(struct wrapper_device_memory, mem,
                            &device->device_memory_list, link) {
      wrapper_device_memory_destroy(mem);
   }
   
   simple_mtx_unlock(&device->resource_mutex);

   wrapper_emu_finish_device(device);
   
   list_for_each_entry_safe(struct vk_queue, queue, &device->vk.queues, link) {
      vk_queue_finish(queue);
      vk_free2(&device->vk.alloc, pAllocator, queue);
   }
   if (device->dispatch_handle != VK_NULL_HANDLE) {
      device->dispatch_table.DestroyDevice(device->
         dispatch_handle, pAllocator);
   }
   simple_mtx_destroy(&device->resource_mutex);
   vk_device_finish(&device->vk);
   vk_free2(&device->vk.alloc, pAllocator, device);
}

static uint64_t
unwrap_device_object(VkObjectType objectType,
                     uint64_t objectHandle)
{
   switch(objectType) {
   case VK_OBJECT_TYPE_DEVICE:
      return (uint64_t)(uintptr_t)wrapper_device_from_handle((VkDevice)(uintptr_t)objectHandle)->dispatch_handle;
   case VK_OBJECT_TYPE_QUEUE:
      return (uint64_t)(uintptr_t)wrapper_queue_from_handle((VkQueue)(uintptr_t)objectHandle)->dispatch_handle;
   case VK_OBJECT_TYPE_COMMAND_BUFFER:
      return (uint64_t)(uintptr_t)wrapper_command_buffer_from_handle((VkCommandBuffer)(uintptr_t)objectHandle)->dispatch_handle;
   default:
      return objectHandle;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
wrapper_SetPrivateData(VkDevice _device, VkObjectType objectType,
                       uint64_t objectHandle,
                       VkPrivateDataSlot privateDataSlot,
                       uint64_t data) {
   VK_FROM_HANDLE(wrapper_device, device, _device);

   uint64_t object_handle = unwrap_device_object(objectType, objectHandle);
   return device->dispatch_table.SetPrivateData(device->dispatch_handle,
      objectType, object_handle, privateDataSlot, data);
}

VKAPI_ATTR void VKAPI_CALL
wrapper_GetPrivateData(VkDevice _device, VkObjectType objectType,
                       uint64_t objectHandle,
                       VkPrivateDataSlot privateDataSlot,
                       uint64_t* pData) {
   VK_FROM_HANDLE(wrapper_device, device, _device);

   uint64_t object_handle = unwrap_device_object(objectType, objectHandle);
   return device->dispatch_table.GetPrivateData(device->dispatch_handle,
      objectType, object_handle, privateDataSlot, pData);
}
