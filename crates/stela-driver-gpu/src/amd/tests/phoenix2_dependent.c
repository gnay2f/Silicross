/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "phoenix2_execute.h"
#include "phoenix2_model.h"
#include "amd/common/sid.h"
#include "radv_device.h"
#include "radv_pipeline_compute.h"
#include "radv_shader.h"
#include "vk_internal_exts.h"

#include <stdio.h>

#define API(X)                                                                                             \
   X(vkCreatePipelineLayout)                                                                               \
   X(vkCreateComputePipelines) X(vkGetPipelineExecutablePropertiesKHR) X(vkCreateBuffer)                   \
       X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory)           \
           X(vkGetBufferDeviceAddress) X(vkCreateCommandPool) X(vkAllocateCommandBuffers)                  \
               X(vkBeginCommandBuffer) X(vkCmdBindPipeline) X(vkCmdPushConstants) X(vkCmdDispatch)         \
                   X(vkCmdPipelineBarrier) X(vkEndCommandBuffer) X(vkCreateFence) X(vkCreateSemaphore)     \
                       X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkWaitForFences) X(vkDestroySemaphore)       \
                           X(vkDestroyFence) X(vkDestroyCommandPool) X(vkUnmapMemory) X(vkDestroyBuffer)   \
                               X(vkFreeMemory) X(vkDestroyPipeline) X(vkDestroyPipelineLayout)

struct run {
#define MEMBER(name) PFN_##name name;
   API(MEMBER)
#undef MEMBER
   VkDevice device;
   VkQueue queue;
   VkCommandPool pool;
   VkPhysicalDeviceMemoryProperties memory_types;
};

struct shader {
   nir_shader *nir;
   VkPipelineLayout layout;
   VkPipeline pipeline;
   struct phoenix2_dispatch dispatch;
};

struct buffer {
   VkBuffer object;
   VkDeviceMemory memory;
   uint8_t *mapping;
   uint64_t va;
};

struct chain {
   struct buffer intermediate, final;
   VkSemaphore timeline;
   VkFence fence[2];
};

enum { BUFFER_BYTES = PHOENIX2_BYTES + 2 * PHOENIX2_GUARD };
static const uint64_t wait_ns = 100000000;

#define REQUIRE(condition)                                                                                 \
   do {                                                                                                    \
      if (!(condition)) {                                                                                  \
         fprintf(stderr, "Phoenix2 dependent %s:%d: %s\n", __func__, __LINE__, #condition);                \
         return false;                                                                                     \
      }                                                                                                    \
   } while (0)

#define TRY(expr) REQUIRE((expr) == VK_SUCCESS)

static bool compile(struct run *r, struct shader *s, const nir_shader_compiler_options *options,
                    unsigned wave, unsigned arguments, const char *path) {
   s->nir = phoenix2_translate(path, options, arguments);
   REQUIRE(s->nir);
   TRY(r->vkCreatePipelineLayout(
       r->device,
       &(VkPipelineLayoutCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
           .pushConstantRangeCount = 1,
           .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 * arguments},
       },
       NULL, &s->layout));
   const VkPipelineShaderStageNirCreateInfoMESA stage = {
       .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
       .nir = s->nir,
   };
   TRY(r->vkCreateComputePipelines(
       r->device, VK_NULL_HANDLE, 1,
       &(VkComputePipelineCreateInfo){
           .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
           .stage =
               {
                   .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .pName = "main",
                   .pNext =
                       &(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo){
                           .sType =
                               VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                           .pNext = &stage,
                           .requiredSubgroupSize = wave,
                       },
               },
           .layout = s->layout,
       },
       NULL, &s->pipeline));
   VkPipelineExecutablePropertiesKHR properties = {
       .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR,
   };
   uint32_t count = 1;
   TRY(r->vkGetPipelineExecutablePropertiesKHR(r->device,
                                               &(VkPipelineInfoKHR){
                                                   .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR,
                                                   .pipeline = s->pipeline,
                                               },
                                               &count, &properties));
   VK_FROM_HANDLE(radv_device, device, r->device);
   VK_FROM_HANDLE(radv_pipeline, compiled, s->pipeline);
   const struct radv_shader *shader = compiled->shaders[MESA_SHADER_COMPUTE];
   struct radv_compute_pipeline_metadata metadata;
   radv_get_compute_shader_metadata(device, shader, &metadata);
   REQUIRE(count == 1 && properties.subgroupSize == wave && shader->info.wave_size == wave);
   REQUIRE(metadata.wave32 == (wave == 32) &&
           metadata.inline_push_const_mask == ((1u << (2 * arguments)) - 1));
   REQUIRE((metadata.push_const_sgpr >> 16) == (R_00B900_COMPUTE_USER_DATA_0 - SI_SH_REG_OFFSET) / 4);
   REQUIRE(shader->exec_size && shader->exec_size <= PHOENIX2_MAX_CODE);
   REQUIRE(!shader->config.scratch_bytes_per_wave && !shader->config.lds_size);
   s->dispatch = (struct phoenix2_dispatch){
       .code_va = radv_shader_get_va(shader),
       .code_size = shader->exec_size,
       .code = shader->code,
       .wave = wave,
       .push_sgpr = metadata.push_const_sgpr >> 16,
   };
   printf("SHADER_%c wave=%u workgroup=%u sgprs=%u vgprs=%u bytes=%u\n", arguments == 1 ? 'A' : 'B', wave,
          PHOENIX2_LANES, shader->config.num_sgprs, shader->config.num_vgprs, shader->exec_size);
   phoenix2_dump(arguments == 1 ? "ISA_A" : "ISA_B", shader->code, shader->exec_size);
   return true;
}

static bool allocate(struct run *r, struct buffer *b) {
   TRY(r->vkCreateBuffer(
       r->device,
       &(VkBufferCreateInfo){
           .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
           .size = BUFFER_BYTES,
           .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
       },
       NULL, &b->object));
   VkMemoryRequirements req;
   r->vkGetBufferMemoryRequirements(r->device, b->object, &req);
   const unsigned flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   unsigned type = 0;
   while (type < r->memory_types.memoryTypeCount &&
          (!(req.memoryTypeBits & (1u << type)) ||
           (r->memory_types.memoryTypes[type].propertyFlags & flags) != flags))
      type++;
   REQUIRE(type < r->memory_types.memoryTypeCount);
   /* Separate winsys BOs rather than shared slab slices. */
   TRY(r->vkAllocateMemory(r->device,
                           &(VkMemoryAllocateInfo){
                               .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .pNext =
                                   &(VkMemoryAllocateFlagsInfo){
                                       .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                       .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
                                   },
                               .allocationSize = MAX2(req.size, 2 * 1024 * 1024),
                               .memoryTypeIndex = type,
                           },
                           NULL, &b->memory));
   TRY(r->vkBindBufferMemory(r->device, b->object, b->memory, 0));
   void *map;
   TRY(r->vkMapMemory(r->device, b->memory, 0, BUFFER_BYTES, 0, &map));
   b->mapping = map;
   memset(map, 0xa5, BUFFER_BYTES);
   b->va = r->vkGetBufferDeviceAddress(r->device,
                                       &(VkBufferDeviceAddressInfo){
                                           .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                           .buffer = b->object,
                                       }) +
           PHOENIX2_GUARD;
   REQUIRE(b->va > PHOENIX2_GUARD);
   return true;
}

static void free_buffer(struct run *r, struct buffer *b) {
   if (b->mapping)
      r->vkUnmapMemory(r->device, b->memory);
   r->vkDestroyBuffer(r->device, b->object, NULL);
   r->vkFreeMemory(r->device, b->memory, NULL);
}

static bool new_chain(struct run *r, struct chain *chain, unsigned batch) {
   REQUIRE(allocate(r, &chain->intermediate));
   REQUIRE(allocate(r, &chain->final));
   const uint32_t seed = batch ? 0x314289b0u : 0x80ff0100u;
   for (unsigned i = 0; i < PHOENIX2_LANES; i++) {
      const uint32_t word = seed + i * 0x10101u;
      memcpy(chain->intermediate.mapping + PHOENIX2_GUARD + i * sizeof(word), &word, sizeof(word));
   }
   REQUIRE(phoenix2_model_batch(batch, chain->intermediate.va, chain->final.va));
   TRY(r->vkCreateSemaphore(r->device,
                            &(VkSemaphoreCreateInfo){
                                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                .pNext =
                                    &(VkSemaphoreTypeCreateInfo){
                                        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                    },
                            },
                            NULL, &chain->timeline));
   for (unsigned i = 0; i < 2; i++)
      TRY(r->vkCreateFence(r->device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO},
                           NULL, &chain->fence[i]));
   return true;
}

static bool submit_job(struct run *r, const struct shader *shader, struct chain chains[PHOENIX2_BATCHES],
                       unsigned index, bool consumer, enum phoenix2_fault fault, VkResult *result) {
   struct chain *chain = &chains[index];
   struct phoenix2_dispatch job = shader->dispatch;
   job.stage = consumer ? PHOENIX2_CONSUMER : PHOENIX2_PRODUCER;
   job.batch = index;
   job.input_va = chains[fault == PHOENIX2_FOREIGN_BUFFER ? 1 : index].intermediate.va;
   job.buffer_va = chain->intermediate.va;
   if (consumer && fault != PHOENIX2_OVERLAP)
      job.buffer_va = chain->final.va;
   VkCommandBuffer cmd;
   TRY(r->vkAllocateCommandBuffers(r->device,
                                   &(VkCommandBufferAllocateInfo){
                                       .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = r->pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = 1,
                                   },
                                   &cmd));
   TRY(r->vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){
                                        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                                    }));
   r->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pipeline);
   const uint64_t addresses[] = {consumer ? job.input_va : job.buffer_va, job.buffer_va};
   r->vkCmdPushConstants(cmd, shader->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         consumer ? sizeof(addresses) : sizeof(addresses[0]), addresses);
   r->vkCmdDispatch(cmd, 1, 1, 1);
   if (fault != PHOENIX2_NO_BARRIER)
      r->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                              &(VkMemoryBarrier){
                                  .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                  .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                              },
                              0, NULL, 0, NULL);
   TRY(r->vkEndCommandBuffer(cmd));
   const bool waits = consumer && fault != PHOENIX2_MISSING && fault != PHOENIX2_EARLY;
   const uint64_t point = PHOENIX2_POINT;
   const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
   /* Associate this exact Vulkan fence with its DRM wait and signal handle. */
   phoenix2_model_track_fence();
   REQUIRE(r->vkWaitForFences(r->device, 1, &chain->fence[consumer], VK_TRUE, 0) == VK_TIMEOUT);
   phoenix2_model_arm(&job);
   *result =
       r->vkQueueSubmit(r->queue, 1,
                        &(VkSubmitInfo){
                            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                            .pNext =
                                &(VkTimelineSemaphoreSubmitInfo){
                                    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                    .waitSemaphoreValueCount = waits,
                                    .pWaitSemaphoreValues = &point,
                                    .signalSemaphoreValueCount = !consumer,
                                    .pSignalSemaphoreValues = &point,
                                },
                            .waitSemaphoreCount = waits,
                            .pWaitSemaphores = &chains[fault == PHOENIX2_FOREIGN_SYNC ? 1 : index].timeline,
                            .pWaitDstStageMask = &stage,
                            .commandBufferCount = 1,
                            .pCommandBuffers = &cmd,
                            .signalSemaphoreCount = !consumer,
                            .pSignalSemaphores = &chain->timeline,
                        },
                        chain->fence[consumer]);
   return true;
}

static bool guards(const struct buffer *b) {
   for (unsigned i = 0; i < PHOENIX2_GUARD; i++)
      if (b->mapping[i] != 0xa5 || b->mapping[BUFFER_BYTES - 1 - i] != 0xa5)
         return false;
   return true;
}

static bool exercise(struct run *r, const struct shader shaders[2], struct chain chains[PHOENIX2_BATCHES],
                     const char **outcome) {
   const enum phoenix2_fault fault = phoenix2_fault();
   const bool mutation = fault == PHOENIX2_STALE || fault == PHOENIX2_PARTIAL || fault == PHOENIX2_WRONG;
   const unsigned count =
       fault == PHOENIX2_NONE || fault == PHOENIX2_FOREIGN_BUFFER || fault == PHOENIX2_FOREIGN_SYNC
           ? PHOENIX2_BATCHES
           : 1;
   VkResult submitted;
   uint32_t words[PHOENIX2_LANES];
   for (unsigned i = 0; i < count; i++)
      REQUIRE(new_chain(r, &chains[i], i));
   /* Complete both producers before either consumer, with distinct buffers
    * and distinct timeline objects at the same numeric point. */
   for (unsigned i = 0; i < count; i++) {
      REQUIRE(submit_job(r, &shaders[0], chains, i, false, PHOENIX2_NONE, &submitted));
      REQUIRE(submitted == VK_SUCCESS);
      if (fault != PHOENIX2_EARLY)
         TRY(r->vkWaitForFences(r->device, 1, &chains[i].fence[0], VK_TRUE, wait_ns));
   }
   for (unsigned i = 0; i < count; i++) {
      REQUIRE(submit_job(r, &shaders[1], chains, i, true, fault, &submitted));
      switch (fault) {
      case PHOENIX2_MISSING:
      case PHOENIX2_EARLY:
      case PHOENIX2_REJECT_B:
      case PHOENIX2_BAD_SYNC:
      case PHOENIX2_OVERLAP:
      case PHOENIX2_FOREIGN_BUFFER:
      case PHOENIX2_FOREIGN_SYNC:
         REQUIRE(submitted == VK_ERROR_DEVICE_LOST);
         REQUIRE(!phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
         *outcome = "submission-refused";
         return true;
      default:
         REQUIRE(submitted == VK_SUCCESS);
      }
      if (fault == PHOENIX2_DESTROY) {
         REQUIRE(phoenix2_model_probe_destroy());
         REQUIRE(!phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
         *outcome = "destruction-refused";
         return true;
      }
      if (fault == PHOENIX2_PREMATURE) {
         REQUIRE(!phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
         *outcome = "premature-readback-refused";
         return true;
      }
      VkResult waited = r->vkWaitForFences(r->device, 1, &chains[i].fence[1], VK_TRUE, wait_ns);
      if (fault == PHOENIX2_CANCEL_B) {
         REQUIRE(waited == VK_TIMEOUT);
         REQUIRE(!phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
         *outcome = "completion-canceled";
         return true;
      }
      REQUIRE(waited == VK_SUCCESS);
      if (fault == PHOENIX2_NO_BARRIER) {
         REQUIRE(!phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
         *outcome = "visibility-refused";
         return true;
      }
      REQUIRE(phoenix2_model_read(i, PHOENIX2_PRODUCER, words));
      phoenix2_dump(mutation ? "MUTATED_A" : i ? "INTERMEDIATE1" : "INTERMEDIATE0", words, sizeof(words));
      REQUIRE(phoenix2_model_read(i, PHOENIX2_CONSUMER, words));
      phoenix2_dump(mutation ? "MUTATED_B" : i ? "FINAL1" : "FINAL0", words, sizeof(words));
   }
   *outcome = mutation ? "mutation-observed" : "readbacks-observed";
   return true;
}

int phoenix2_dependent(VkPhysicalDevice physical, VkDevice device, uint32_t family,
                       PFN_vkGetDeviceProcAddr proc,
                       PFN_vkGetPhysicalDeviceMemoryProperties memory_properties,
                       const nir_shader_compiler_options *options, unsigned wave, const char *producer,
                       const char *consumer) {
   struct run run = {.device = device};
#define LOAD(name) run.name = (PFN_##name)proc(device, #name);
   API(LOAD)
#undef LOAD
   struct shader shaders[2] = {0};
   struct chain chains[PHOENIX2_BATCHES] = {0};
   memory_properties(physical, &run.memory_types);
   run.vkGetDeviceQueue(device, family, 0, &run.queue);
   const char *outcome = NULL;
   const bool ok = compile(&run, &shaders[0], options, wave, 1, producer) &&
                   compile(&run, &shaders[1], options, wave, 2, consumer) &&
                   run.vkCreateCommandPool(device,
                                           &(VkCommandPoolCreateInfo){
                                               .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = family,
                                           },
                                           NULL, &run.pool) == VK_SUCCESS &&
                   exercise(&run, shaders, chains, &outcome);
   bool retired = phoenix2_model_retire();
   run.vkDestroyCommandPool(device, run.pool, NULL);
   for (unsigned i = 0; i < PHOENIX2_BATCHES; i++) {
      struct chain *chain = &chains[i];
      for (unsigned j = 0; j < 2; j++)
         run.vkDestroyFence(device, chain->fence[j], NULL);
      run.vkDestroySemaphore(device, chain->timeline, NULL);
      retired &= !chain->intermediate.mapping || guards(&chain->intermediate);
      retired &= !chain->final.mapping || guards(&chain->final);
      free_buffer(&run, &chain->final);
      free_buffer(&run, &chain->intermediate);
   }
   for (unsigned i = 0; i < 2; i++) {
      run.vkDestroyPipeline(device, shaders[i].pipeline, NULL);
      run.vkDestroyPipelineLayout(device, shaders[i].layout, NULL);
      ralloc_free(shaders[i].nir);
   }
   if (!ok || !retired)
      return 1;
   printf("OUTCOME %s\n", outcome);
   return 0;
}
