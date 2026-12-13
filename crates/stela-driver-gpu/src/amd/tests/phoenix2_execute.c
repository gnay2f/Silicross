/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "phoenix2_execute.h"
#include "phoenix2_model.h"
#include "air_to_nir.h"
#include "nir_builder.h"
#include "radv_device.h"
#include "radv_pipeline_compute.h"
#include "radv_shader.h"
#include "amd/common/sid.h"
#include "vk_internal_exts.h"

#include <stdio.h>

static nir_def *bind_buffer(nir_builder *b, const struct stela_air_buffer *buffer, void *data)
{
   unsigned *bindings = data;
   if (buffer->index < 7 || buffer->index > 8 || buffer->address_space != 1 || buffer->access != STELA_AIR_READ_WRITE ||
       buffer->type_size != 4 || buffer->type_alignment != 4)
      return NULL;
   unsigned index = buffer->index - 7;
   *bindings |= 1u << index;
   return nir_pack_64_2x32(b, nir_load_push_constant(b, 2, 32, nir_imm_int(b, 8 * index), .range = 8));
}

nir_shader *phoenix2_translate(const char *path, const nir_shader_compiler_options *nir_options,
                               unsigned buffer_count)
{
   FILE *input = fopen(path, "rb");
   if (!input)
      return NULL;
   unsigned char bytes[4096];
   size_t size = fread(bytes, 1, sizeof(bytes), input);
   bool read = !ferror(input) && feof(input);
   if (fclose(input) || !read)
      return NULL;
   /* Darwin bitcode wrapper emitted by llvm-as. Bound both offset and size. */
   const unsigned char *data = bytes;
   if (size >= 20 && !memcmp(bytes, "\xde\xc0\x17\x0b", 4)) {
      uint32_t offset, length;
      memcpy(&offset, bytes + 8, 4);
      memcpy(&length, bytes + 12, 4);
      if (offset < 20 || offset > size || length > size - offset)
         return NULL;
      data += offset;
      size = length;
   }
   unsigned bindings = 0;
   const struct stela_air_options options = {
       .workgroup_size = {PHOENIX2_LANES, 1, 1},
       .max_instructions = 64,
       .bind_buffer = bind_buffer,
       .binding_data = &bindings,
   };
   struct stela_air_error error;
   nir_shader *shader = stela_air_to_nir(data, size, "kernel", nir_options, &options, &error);
   if (!shader || bindings != (1u << buffer_count) - 1) {
      fprintf(stderr, "Phoenix2 AIR translation: %s\n", error.detail);
      ralloc_free(shader);
      return NULL;
   }
   nir_validate_shader(shader, "Phoenix2 execution fixture");
   return shader;
}

static uint32_t input_word(unsigned index) { return 0x80ff0100u + index * 0x10101u; }

void phoenix2_dump(const char *label, const void *data, size_t size)
{
   const uint8_t *bytes = data;
   printf("%s ", label);
   for (size_t i = 0; i < size; i++)
      printf("%02x", bytes[i]);
   puts("");
}

#define LOAD(name) PFN_##name name = (PFN_##name)proc(device, #name)
#define TRY(call)                                                                                            \
   do {                                                                                                      \
      VkResult status = (call);                                                                              \
      if (status != VK_SUCCESS) {                                                                            \
         fprintf(stderr, "Phoenix2 %s: %d\n", #call, status);                                                \
         goto cleanup;                                                                                       \
      }                                                                                                      \
   } while (0)
#define REQUIRE(condition)                                                                                   \
   do {                                                                                                      \
      if (!(condition)) {                                                                                    \
         fprintf(stderr, "Phoenix2 %s:%d: %s\n", __func__, __LINE__, #condition);                            \
         goto cleanup;                                                                                       \
      }                                                                                                      \
   } while (0)

int phoenix2_execute(VkPhysicalDevice physical, VkDevice device, uint32_t family,
                     PFN_vkGetDeviceProcAddr proc, PFN_vkGetPhysicalDeviceMemoryProperties memory_properties,
                     const nir_shader_compiler_options *options, unsigned wave, const char *bitcode)
{
   LOAD(vkCreatePipelineLayout);
   LOAD(vkCreateComputePipelines);
   LOAD(vkGetPipelineExecutablePropertiesKHR);
   LOAD(vkCreateBuffer);
   LOAD(vkGetBufferMemoryRequirements);
   LOAD(vkAllocateMemory);
   LOAD(vkBindBufferMemory);
   LOAD(vkMapMemory);
   LOAD(vkGetBufferDeviceAddress);
   LOAD(vkCreateCommandPool);
   LOAD(vkAllocateCommandBuffers);
   LOAD(vkGetDeviceQueue);
   LOAD(vkBeginCommandBuffer);
   LOAD(vkCmdBindPipeline);
   LOAD(vkCmdPushConstants);
   LOAD(vkCmdDispatch);
   LOAD(vkEndCommandBuffer);
   LOAD(vkCreateFence);
   LOAD(vkCreateSemaphore);
   LOAD(vkSignalSemaphore);
   LOAD(vkQueueSubmit);
   LOAD(vkWaitForFences);
   LOAD(vkDestroySemaphore);
   LOAD(vkDestroyFence);
   LOAD(vkDestroyCommandPool);
   LOAD(vkUnmapMemory);
   LOAD(vkDestroyBuffer);
   LOAD(vkFreeMemory);
   LOAD(vkDestroyPipeline);
   LOAD(vkDestroyPipelineLayout);

   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   VkSemaphore dependency = VK_NULL_HANDLE;
   void *mapping = NULL;
   int result = 1;
   const enum phoenix2_fault fault = phoenix2_fault();
   const char *outcome = NULL;
   nir_shader *nir = phoenix2_translate(bitcode, options, 1);
   REQUIRE(nir);
   TRY(vkCreatePipelineLayout(
       device,
       &(VkPipelineLayoutCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
           .pushConstantRangeCount = 1,
           .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, 8},
       },
       NULL, &layout));
   const VkPipelineShaderStageNirCreateInfoMESA stage = {
       .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
       .nir = nir,
   };
   const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup = {
       .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
       .pNext = &stage,
       .requiredSubgroupSize = wave,
   };
   TRY(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1,
                                &(VkComputePipelineCreateInfo){
                                    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                    .stage =
                                        {
                                            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            .pNext = &subgroup,
                                            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                            .pName = "main",
                                        },
                                    .layout = layout,
                                },
                                NULL, &pipeline));

   VkPipelineExecutablePropertiesKHR properties = {
       .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR,
   };
   uint32_t count = 1;
   TRY(vkGetPipelineExecutablePropertiesKHR(device,
                                            &(VkPipelineInfoKHR){
                                                .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR,
                                                .pipeline = pipeline,
                                            },
                                            &count, &properties));

   VK_FROM_HANDLE(radv_device, radv, device);
   VK_FROM_HANDLE(radv_pipeline, compiled, pipeline);
   const struct radv_shader *shader = compiled->shaders[MESA_SHADER_COMPUTE];
   struct radv_compute_pipeline_metadata metadata;
   radv_get_compute_shader_metadata(radv, shader, &metadata);
   REQUIRE(count == 1 && properties.subgroupSize == wave && shader->info.wave_size == wave);
   REQUIRE(metadata.wave32 == (wave == 32) && metadata.inline_push_const_mask == 3);
   REQUIRE((metadata.push_const_sgpr >> 16) == (R_00B900_COMPUTE_USER_DATA_0 - SI_SH_REG_OFFSET) / 4);
   REQUIRE(shader->exec_size && shader->exec_size <= PHOENIX2_MAX_CODE);
   REQUIRE(shader->config.scratch_bytes_per_wave == 0 && shader->config.lds_size == 0);
   printf("SHADER wave=%u workgroup=%u sgprs=%u vgprs=%u bytes=%u\n", wave, PHOENIX2_LANES,
          shader->config.num_sgprs, shader->config.num_vgprs, shader->exec_size);
   phoenix2_dump("ISA", shader->code, shader->exec_size);

   const size_t bytes = PHOENIX2_BYTES + 2 * PHOENIX2_GUARD;
   TRY(vkCreateBuffer(
       device,
       &(VkBufferCreateInfo){
           .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
           .size = bytes,
           .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
       },
       NULL, &buffer));
   VkMemoryRequirements requirements;
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   VkPhysicalDeviceMemoryProperties types;
   memory_properties(physical, &types);
   const unsigned type_flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   unsigned type = 0;
   while (type < types.memoryTypeCount &&
          (!(requirements.memoryTypeBits & (1u << type)) ||
           (types.memoryTypes[type].propertyFlags & type_flags) != type_flags))
      type++;
   REQUIRE(type < types.memoryTypeCount);
   const VkMemoryAllocateFlagsInfo flags = {
       .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
       .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
   };
   /* Keep this fixture out of the winsys slab allocator. */
   phoenix2_model_allocation_phase(true);
   VkResult allocated = vkAllocateMemory(device,
                                         &(VkMemoryAllocateInfo){
                                             .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                             .pNext = &flags,
                                             .allocationSize = MAX2(requirements.size, 2 * 1024 * 1024),
                                             .memoryTypeIndex = type,
                                         },
                                         NULL, &memory);
   phoenix2_model_allocation_phase(false);
   if (fault == PHOENIX2_ALLOCATE) {
      REQUIRE(allocated == VK_ERROR_OUT_OF_DEVICE_MEMORY || allocated == VK_ERROR_OUT_OF_HOST_MEMORY);
      outcome = "allocation";
      goto cleanup;
   }
   REQUIRE(allocated == VK_SUCCESS);
   TRY(vkBindBufferMemory(device, buffer, memory, 0));
   TRY(vkMapMemory(device, memory, 0, bytes, 0, &mapping));
   memset(mapping, 0xa5, bytes);
   uint32_t *words = (void *)((uint8_t *)mapping + PHOENIX2_GUARD);
   for (unsigned i = 0; i < PHOENIX2_LANES; i++)
      words[i] = input_word(i);
   uint64_t address = vkGetBufferDeviceAddress(device,
                                               &(VkBufferDeviceAddressInfo){
                                                   .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                                   .buffer = buffer,
                                               }) +
                      PHOENIX2_GUARD;
   REQUIRE(address > PHOENIX2_GUARD);

   TRY(vkCreateCommandPool(device,
                           &(VkCommandPoolCreateInfo){
                               .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                               .queueFamilyIndex = family,
                           },
                           NULL, &pool));
   VkCommandBuffer cmd;
   TRY(vkAllocateCommandBuffers(device,
                                &(VkCommandBufferAllocateInfo){
                                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                    .commandPool = pool,
                                    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                    .commandBufferCount = 1,
                                },
                                &cmd));
   TRY(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){
                                     .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                                 }));
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   const uint64_t argument = fault == PHOENIX2_RANGE ? address + 4 : address;
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(argument), &argument);
   vkCmdDispatch(cmd, 1, 1, 1);
   TRY(vkEndCommandBuffer(cmd));

   TRY(vkCreateFence(device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL,
                     &fence));
   TRY(vkCreateSemaphore(device,
                         &(VkSemaphoreCreateInfo){
                             .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                             .pNext =
                                 &(VkSemaphoreTypeCreateInfo){
                                     .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                     .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                 },
                         },
                         NULL, &dependency));
   REQUIRE(vkWaitForFences(device, 1, &fence, VK_TRUE, 0) == VK_TIMEOUT);
   const uint64_t point = 5;
   TRY(vkSignalSemaphore(device, &(VkSemaphoreSignalInfo){
                                     .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                     .semaphore = dependency,
                                     .value = point,
                                 }));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   const struct phoenix2_dispatch dispatch = {
       .code_va = radv_shader_get_va(shader),
       .buffer_va = address,
       .code_size = shader->exec_size,
       .wave = fault == PHOENIX2_METADATA ? 128 : wave,
       .push_sgpr = metadata.push_const_sgpr >> 16,
       .code = shader->code,
   };
   phoenix2_model_arm(&dispatch);
   const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
   VkResult submitted = vkQueueSubmit(queue, 1,
                                      &(VkSubmitInfo){
                                          .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                          .pNext =
                                              &(VkTimelineSemaphoreSubmitInfo){
                                                  .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                  .waitSemaphoreValueCount = 1,
                                                  .pWaitSemaphoreValues = &point,
                                              },
                                          .waitSemaphoreCount = 1,
                                          .pWaitSemaphores = &dependency,
                                          .pWaitDstStageMask = &stages,
                                          .commandBufferCount = 1,
                                          .pCommandBuffers = &cmd,
                                      },
                                      fence);
   if (fault == PHOENIX2_SUBMIT || fault == PHOENIX2_RANGE || fault == PHOENIX2_METADATA ||
       fault == PHOENIX2_SYNC) {
      REQUIRE(submitted == VK_ERROR_DEVICE_LOST);
      outcome = "submission-refused";
   } else {
      REQUIRE(submitted == VK_SUCCESS);
      VkResult waited = vkWaitForFences(device, 1, &fence, VK_TRUE, 100000000);
      if (fault == PHOENIX2_INCOMPLETE) {
         REQUIRE(waited == VK_TIMEOUT);
         outcome = "missing-completion";
      } else if (fault == PHOENIX2_FENCE || fault == PHOENIX2_INTERRUPT) {
         REQUIRE(waited < VK_SUCCESS);
         outcome = "wait-refused";
      } else {
         REQUIRE(waited == VK_SUCCESS);
         bool matches = true;
         for (unsigned i = 0; i < PHOENIX2_LANES; i++)
            matches &= words[i] == (input_word(i) ^ i);
         REQUIRE(matches == (fault == PHOENIX2_NONE));
         outcome = matches ? "qualified" : "readback-refused";
         if (matches)
            phoenix2_dump("READBACK", words, PHOENIX2_BYTES);
      }
   }
   for (unsigned i = 0; i < PHOENIX2_GUARD; i++) {
      REQUIRE(((const uint8_t *)mapping)[i] == 0xa5);
      REQUIRE(((const uint8_t *)mapping)[bytes - 1 - i] == 0xa5);
   }
   if (fault != PHOENIX2_NONE && fault != PHOENIX2_READBACK)
      for (unsigned i = 0; i < PHOENIX2_LANES; i++)
         REQUIRE(words[i] == input_word(i));

cleanup:
   /* The model is synchronous and owns any uncompleted job. Cancel it before
    * releasing resources, including on paths where real Vulkan would require
    * device-loss handling or waiting for ownership to return. */
   if (!phoenix2_model_retire())
      outcome = NULL;
   vkDestroySemaphore(device, dependency, NULL);
   vkDestroyFence(device, fence, NULL);
   vkDestroyCommandPool(device, pool, NULL);
   if (mapping)
      vkUnmapMemory(device, memory);
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, memory, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   ralloc_free(nir);
   if (outcome) {
      printf("OUTCOME %s\n", outcome);
      result = 0;
   }
   return result;
}
