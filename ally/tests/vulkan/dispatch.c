/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

enum { LANES = 64, PAYLOAD = LANES * 4, CHAINS = 2, GPU_BUDGET = 8 * 1024 * 1024 };
static const uint64_t FENCE_NS = 100000000;
static const char *layer = "VK_LAYER_KHRONOS_validation";

struct validation {
    atomic_uint warnings, errors, hazards;
};

struct area {
    VkBuffer buffer;
    VkDeviceMemory memory;
    unsigned char *mapped;
    VkDeviceSize bytes;
};
enum { A, B, SUB_A, SUB_B, AREAS };

struct chain {
    struct area areas[AREAS];
    VkDescriptorSet sets[2];
    VkFence fences[2];
    VkSemaphore timeline;
    VkCommandBuffer commands[2];
};

struct objects {
    struct validation validation;
    VkInstance instance;
    VkDebugUtilsMessengerEXT messenger;
    VkPhysicalDevice physical;
    VkDevice device;
    VkPipelineLayout layout;
    VkDescriptorSetLayout bindings;
    VkDescriptorPool descriptors;
    VkCommandPool commands;
    VkShaderModule modules[2];
    VkPipeline pipelines[2];
    VkQueue queue;
    VkPhysicalDeviceMemoryProperties memory_types;
    VkDeviceSize guard, allocated;
    uint32_t family;
    struct chain chain[CHAINS];
    unsigned buffers, memory, maps, semaphores, fences, completed;
    bool queue_owned;
};

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "check %s:%d: %s\n", __func__, __LINE__, #expr); return false; } } while (0)
#define VK(expr) do { VkResult result = (expr); if (result != VK_SUCCESS) { fprintf(stderr, "vulkan %s: %d\n", #expr, result); return false; } } while (0)

static VKAPI_ATTR VkBool32 VKAPI_CALL message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT *data, void *opaque)
{
    (void)type;
    struct validation *v = opaque;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        atomic_fetch_add(&v->errors, 1);
    else
        atomic_fetch_add(&v->warnings, 1);
    if (data->pMessageIdName && !strcmp(data->pMessageIdName, "SYNC-HAZARD-WRITE-AFTER-WRITE"))
        atomic_fetch_add(&v->hazards, 1);
    /* Validation IDs carry no object handles, filesystem paths or hardware identity. */
    const char *id = data->pMessageIdName;
    if (id && id[strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")] == 0)
        fprintf(stderr, "validation %s\n", id);
    return VK_FALSE;
}

static bool instance(struct objects *o)
{
    const char *exts[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME};
    const VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    const VkDebugUtilsMessengerCreateInfoEXT debug = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = message, .pUserData = &o->validation,
    };
    const VkValidationFeaturesEXT validation = {
        .sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, .pNext = &debug,
        .enabledValidationFeatureCount = 1, .pEnabledValidationFeatures = &sync,
    };
    VK(vkCreateInstance(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &validation,
        .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                 .pApplicationName = "Silicross qualification",
                                                 .apiVersion = VK_API_VERSION_1_3},
        .enabledLayerCount = 1, .ppEnabledLayerNames = &layer,
        .enabledExtensionCount = sizeof(exts) / sizeof(exts[0]), .ppEnabledExtensionNames = exts,
    }, NULL, &o->instance));
    PFN_vkCreateDebugUtilsMessengerEXT create =
        (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(o->instance, "vkCreateDebugUtilsMessengerEXT");
    CHECK(create);
    VK(create(o->instance, &debug, NULL, &o->messenger));
    return true;
}

/* Require a minimal /dev. Physical mode admits exactly the render node
 * bound by the launcher, and matches its dev_t to the driver's DRM claim. */
static bool nodes(const char *node, struct stat *st)
{
    if (!node)
        return access("/dev/dri", F_OK) == -1 && errno == ENOENT;
    const char *base = strrchr(node, '/');
    CHECK(base && !strncmp(node, "/dev/dri/renderD", 16) && !strncmp(base, "/renderD", 8));
    CHECK(lstat(node, st) == 0 && S_ISCHR(st->st_mode));
    DIR *dir = opendir("/dev/dri");
    CHECK(dir);
    unsigned seen = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        seen += strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
    closedir(dir);
    CHECK(seen == 1);
    return true;
}

struct capabilities {
    uint32_t normal, min, max, max_groups;
    bool required_sizes;
};

static bool supported(const struct capabilities *sizes, uint32_t size)
{
    return sizes->required_sizes && size && !(size & (size - 1)) && size <= LANES &&
           size >= sizes->min && size <= sizes->max && LANES / size <= sizes->max_groups;
}

static bool select_device(struct objects *o, const struct stat *node, struct capabilities *sizes)
{
    uint32_t count = 0;
    VK(vkEnumeratePhysicalDevices(o->instance, &count, NULL));
    CHECK(count == 1);
    VK(vkEnumeratePhysicalDevices(o->instance, &count, &o->physical));
    /* The software ICD may expose no DRM properties. Query that extension
     * only in physical mode, after checking that RADV advertises it. */
    if (node) {
        uint32_t extensions = 0;
        VkExtensionProperties entries[512];
        VK(vkEnumerateDeviceExtensionProperties(o->physical, NULL, &extensions, NULL));
        CHECK(extensions <= sizeof(entries) / sizeof(entries[0]));
        VK(vkEnumerateDeviceExtensionProperties(o->physical, NULL, &extensions, entries));
        bool drm = false;
        for (unsigned i = 0; i < extensions; i++)
            drm |= !strcmp(entries[i].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        CHECK(drm);
    }
    VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceSubgroupProperties subgroup = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceSubgroupSizeControlProperties control = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES,
        .pNext = &subgroup,
    };
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
                                                .pNext = &control};
    subgroup.pNext = node ? &drm : NULL;
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                               .pNext = &driver};
    vkGetPhysicalDeviceProperties2(o->physical, &properties);
    if (node) {
        CHECK(driver.driverID == VK_DRIVER_ID_MESA_RADV);
        CHECK(properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
              properties.properties.vendorID == 0x1002 && properties.properties.deviceID == 0x15c8);
        CHECK(drm.hasRender && drm.renderMajor == major(node->st_rdev) && drm.renderMinor == minor(node->st_rdev));
    } else {
        CHECK(driver.driverID == VK_DRIVER_ID_MESA_LLVMPIPE &&
              properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    }
    CHECK(properties.properties.apiVersion >= VK_API_VERSION_1_3);
    CHECK(properties.properties.limits.maxComputeWorkGroupInvocations >= LANES &&
          properties.properties.limits.maxComputeWorkGroupSize[0] >= LANES &&
          properties.properties.limits.maxStorageBufferRange >= PAYLOAD &&
          properties.properties.limits.maxPerStageDescriptorStorageBuffers >= 3);
    CHECK(subgroup.subgroupSize > 0 && (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
          (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT));
    o->guard = properties.properties.limits.minStorageBufferOffsetAlignment;
    if (o->guard < 16)
        o->guard = 16;
    CHECK(o->guard <= 4096);
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .pNext = &f12};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
    vkGetPhysicalDeviceFeatures2(o->physical, &features);
    CHECK(f12.timelineSemaphore);
    *sizes = (struct capabilities){
        .normal = subgroup.subgroupSize, .min = control.minSubgroupSize, .max = control.maxSubgroupSize,
        .max_groups = control.maxComputeWorkgroupSubgroups,
        .required_sizes = f13.subgroupSizeControl && (control.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT),
    };
    printf("DRIVER %u %u %u\n", driver.driverID, properties.properties.apiVersion,
           properties.properties.driverVersion);
    printf("CAPABILITIES %u %u %u %u %u\n", sizes->normal, sizes->min, sizes->max, sizes->max_groups,
           sizes->required_sizes);
    return true;
}

static bool device(struct objects *o, uint32_t size)
{
    uint32_t families = 0;
    VkQueueFamilyProperties candidates[64];
    vkGetPhysicalDeviceQueueFamilyProperties(o->physical, &families, NULL);
    CHECK(families <= sizeof(candidates) / sizeof(candidates[0]));
    vkGetPhysicalDeviceQueueFamilyProperties(o->physical, &families, candidates);
    while (o->family < families &&
           (!(candidates[o->family].queueFlags & VK_QUEUE_COMPUTE_BIT) || !candidates[o->family].queueCount))
        o->family++;
    CHECK(o->family < families);
    const VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .subgroupSizeControl = size != 0,
    };
    const VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = (void *)&f13,
        .timelineSemaphore = VK_TRUE,
    };
    VK(vkCreateDevice(o->physical, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = o->family,
            .queueCount = 1, .pQueuePriorities = &(float){1.0f},
        },
    }, NULL, &o->device));
    vkGetDeviceQueue(o->device, o->family, 0, &o->queue);
    vkGetPhysicalDeviceMemoryProperties(o->physical, &o->memory_types);
    VK(vkCreateCommandPool(o->device, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = o->family,
    }, NULL, &o->commands));
    return true;
}

static bool area(struct objects *o, struct area *buffer)
{
    buffer->bytes = 2 * o->guard + PAYLOAD;
    VK(vkCreateBuffer(o->device, &(VkBufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = buffer->bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    }, NULL, &buffer->buffer));
    o->buffers++;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(o->device, buffer->buffer, &req);
    CHECK(req.size >= buffer->bytes && req.size <= GPU_BUDGET - o->allocated);
    VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    unsigned type = 0;
    while (type < o->memory_types.memoryTypeCount &&
           (!(req.memoryTypeBits & (UINT32_C(1) << type)) ||
            (o->memory_types.memoryTypes[type].propertyFlags & flags) != flags))
        type++;
    CHECK(type < o->memory_types.memoryTypeCount);
    VK(vkAllocateMemory(o->device, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type,
    }, NULL, &buffer->memory));
    o->allocated += req.size;
    o->memory++;
    VK(vkBindBufferMemory(o->device, buffer->buffer, buffer->memory, 0));
    void *mapping = NULL;
    VK(vkMapMemory(o->device, buffer->memory, 0, buffer->bytes, 0, &mapping));
    buffer->mapped = mapping;
    o->maps++;
    memset(mapping, 0xa5, buffer->bytes);
    return true;
}

static bool command_buffers(struct objects *o, unsigned count, VkCommandBuffer *commands)
{
    VK(vkAllocateCommandBuffers(o->device, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = o->commands,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = count,
    }, commands));
    return true;
}

static bool module(struct objects *o, const char *path, VkShaderModule *shader)
{
    FILE *file = fopen(path, "rb");
    CHECK(file);
    uint32_t bytes[1024];
    size_t length = fread(bytes, 1, sizeof(bytes), file);
    bool valid = !ferror(file) && feof(file) && length >= 20 && length % 4 == 0 && bytes[0] == 0x07230203;
    int closed = fclose(file);
    CHECK(valid && !closed);
    VK(vkCreateShaderModule(o->device, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = length, .pCode = bytes,
    }, NULL, shader));
    return true;
}

static bool pipelines(struct objects *o, uint32_t size, bool mutate, char *const sources[2])
{
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VK(vkCreateDescriptorSetLayout(o->device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3, .pBindings = bindings,
    }, NULL, &o->bindings));
    VK(vkCreatePipelineLayout(o->device, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &o->bindings,
    }, NULL, &o->layout));
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = size,
    };
    const uint32_t wrong = 84;
    const VkSpecializationInfo specialization = {
        .mapEntryCount = 1, .pMapEntries = &(VkSpecializationMapEntry){0, 0, 4},
        .dataSize = sizeof(wrong), .pData = &wrong,
    };
    for (unsigned stage = 0; stage < 2; stage++) {
        CHECK(module(o, sources[stage], &o->modules[stage]));
        VK(vkCreateComputePipelines(o->device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = o->layout,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = size ? &required : NULL,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = o->modules[stage], .pName = "main",
                .pSpecializationInfo = stage == B && mutate ? &specialization : NULL,
            },
        }, NULL, &o->pipelines[stage]));
    }
    VK(vkCreateDescriptorPool(o->device, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2 * CHAINS, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 * CHAINS},
    }, NULL, &o->descriptors));
    return true;
}

static bool record(struct objects *o, struct chain *c, unsigned stage)
{
    VkCommandBuffer cmd = c->commands[stage];
    VK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, o->pipelines[stage]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, o->layout, 0, 1, &c->sets[stage], 0, NULL);
    vkCmdDispatch(cmd, 1, 1, 1);
    VkBufferMemoryBarrier barriers[2];
    for (unsigned i = 0; i < 2; i++)
        barriers[i] = (VkBufferMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = c->areas[i ? SUB_A + stage : stage].buffer, .offset = o->guard, .size = PAYLOAD,
        };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 2, barriers, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    return true;
}

static bool chain(struct objects *o, unsigned index)
{
    struct chain *c = &o->chain[index];
    for (unsigned i = 0; i < AREAS; i++)
        CHECK(area(o, &c->areas[i]));
    const uint32_t seed = index ? 0x314289b0 : 0x80ff0100;
    for (unsigned i = 0; i < LANES; i++) {
        const uint32_t word = seed + i * UINT32_C(0x10101);
        memcpy(c->areas[A].mapped + o->guard + i * 4, &word, 4);
    }
    VK(vkCreateSemaphore(o->device, &(VkSemaphoreCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &(VkSemaphoreTypeCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        },
    }, NULL, &c->timeline));
    o->semaphores++;
    const VkDescriptorSetLayout layouts[] = {o->bindings, o->bindings};
    VK(vkAllocateDescriptorSets(o->device, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = o->descriptors,
        .descriptorSetCount = 2, .pSetLayouts = layouts,
    }, c->sets));
    CHECK(command_buffers(o, 2, c->commands));
    for (unsigned stage = 0; stage < 2; stage++) {
        const unsigned areas[] = {A, B, SUB_A + stage};
        VkDescriptorBufferInfo info[3];
        VkWriteDescriptorSet writes[3];
        for (unsigned i = 0; i < 3; i++) {
            info[i] = (VkDescriptorBufferInfo){c->areas[areas[i]].buffer, o->guard, PAYLOAD};
            writes[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c->sets[stage], .dstBinding = i,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info[i],
            };
        }
        vkUpdateDescriptorSets(o->device, 3, writes, 0, NULL);
        VK(vkCreateFence(o->device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO},
                         NULL, &c->fences[stage]));
        o->fences++;
        CHECK(record(o, c, stage));
    }
    return true;
}

static bool work(struct objects *o, uint32_t effective)
{
    const uint64_t point = 7;
    const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    for (unsigned stage = 0; stage < 2; stage++) {
        for (unsigned i = 0; i < CHAINS; i++) {
            struct chain *c = &o->chain[i];
            uint64_t observed;
            VK(vkGetSemaphoreCounterValue(o->device, c->timeline, &observed));
            CHECK(observed == (stage == A ? 0 : point));
            CHECK(vkGetFenceStatus(o->device, c->fences[stage]) == VK_NOT_READY);
            const bool consume = stage == B;
            o->queue_owned = true;
            VK(vkQueueSubmit(o->queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .pNext = &(VkTimelineSemaphoreSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                    .waitSemaphoreValueCount = consume, .pWaitSemaphoreValues = &point,
                    .signalSemaphoreValueCount = !consume, .pSignalSemaphoreValues = &point,
                },
                .waitSemaphoreCount = consume, .pWaitSemaphores = &c->timeline, .pWaitDstStageMask = &compute,
                .commandBufferCount = 1, .pCommandBuffers = &c->commands[stage],
                .signalSemaphoreCount = !consume, .pSignalSemaphores = &c->timeline,
            }, c->fences[stage]));
            VK(vkWaitForFences(o->device, 1, &c->fences[stage], VK_TRUE, FENCE_NS));
            o->queue_owned = false;
            o->completed++;
        }
    }
    for (unsigned i = 0; i < CHAINS; i++) {
        struct chain *c = &o->chain[i];
        for (unsigned j = 0; j < AREAS; j++) {
            const struct area *b = &c->areas[j];
            for (size_t guard = 0; guard < o->guard; guard++)
                CHECK(b->mapped[guard] == 0xa5 && b->mapped[b->bytes - guard - 1] == 0xa5);
        }
        for (unsigned j = SUB_A; j <= SUB_B; j++) {
            for (unsigned lane = 0; lane < LANES; lane++) {
                uint32_t actual;
                memcpy(&actual, c->areas[j].mapped + o->guard + lane * 4, 4);
                CHECK(actual == effective);
            }
        }
        for (unsigned stage = A; stage <= B; stage++) {
            printf("OUTPUT %u %u ", i, stage);
            for (unsigned byte = 0; byte < PAYLOAD; byte++)
                printf("%02x", c->areas[stage].mapped[o->guard + byte]);
            puts("");
        }
    }
    printf("EXECUTED %u %u %llu\n", effective, o->completed, (unsigned long long)o->allocated);
    return true;
}

/* Positive control for the synchronization layer. Record a genuine WAW
 * error on the software path only, and discard the unsubmitted command. */
static bool validation_probe(struct objects *o)
{
    struct area *a = &o->chain[0].areas[A], *b = &o->chain[0].areas[B];
    CHECK(area(o, a) && area(o, b));
    VkCommandBuffer cmd;
    CHECK(command_buffers(o, 1, &cmd));
    VK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
    VkBufferCopy copy = {.size = PAYLOAD};
    vkCmdCopyBuffer(cmd, a->buffer, b->buffer, 1, &copy);
    vkCmdCopyBuffer(cmd, a->buffer, b->buffer, 1, &copy);
    CHECK(atomic_load(&o->validation.hazards) == 1);
    return true;
}

static void destroy(struct objects *o)
{
    unsigned buffers = 0, memory = 0, maps = 0, semaphores = 0, fences = 0;
    if (o->device) {
        vkDestroyCommandPool(o->device, o->commands, NULL);
        vkDestroyDescriptorPool(o->device, o->descriptors, NULL);
        for (unsigned i = 0; i < CHAINS; i++) {
            struct chain *c = &o->chain[i];
            if (c->timeline) {
                vkDestroySemaphore(o->device, c->timeline, NULL);
                semaphores++;
            }
            for (unsigned j = 0; j < 2; j++) {
                if (c->fences[j]) {
                    vkDestroyFence(o->device, c->fences[j], NULL);
                    fences++;
                }
            }
            for (unsigned j = 0; j < AREAS; j++) {
                struct area *b = &c->areas[j];
                if (b->mapped) {
                    vkUnmapMemory(o->device, b->memory);
                    maps++;
                }
                if (b->buffer) {
                    vkDestroyBuffer(o->device, b->buffer, NULL);
                    buffers++;
                }
                if (b->memory) {
                    vkFreeMemory(o->device, b->memory, NULL);
                    memory++;
                }
            }
        }
        for (unsigned j = 0; j < 2; j++) {
            vkDestroyPipeline(o->device, o->pipelines[j], NULL);
            vkDestroyShaderModule(o->device, o->modules[j], NULL);
        }
        vkDestroyPipelineLayout(o->device, o->layout, NULL);
        vkDestroyDescriptorSetLayout(o->device, o->bindings, NULL);
        vkDestroyDevice(o->device, NULL);
    }
    if (o->messenger) {
        PFN_vkDestroyDebugUtilsMessengerEXT release =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(o->instance, "vkDestroyDebugUtilsMessengerEXT");
        release(o->instance, o->messenger, NULL);
    }
    if (o->instance)
        vkDestroyInstance(o->instance, NULL);
    printf("RESOURCES %u/%u %u/%u %u/%u %u/%u %u/%u\n",
           o->buffers, buffers, o->memory, memory, o->maps, maps, o->semaphores, semaphores, o->fences, fences);
}

static bool exercise(struct objects *o, const struct capabilities *sizes, const char *mode, uint32_t size,
                     char *const sources[2])
{
    if (!strcmp(mode, "probe"))
        return true;
    if (!strcmp(mode, "validation"))
        return device(o, 0) && validation_probe(o);
    CHECK(!strcmp(mode, "run") || !strcmp(mode, "mutation"));
    CHECK(!size || supported(sizes, size));
    CHECK(device(o, size) && pipelines(o, size, !strcmp(mode, "mutation"), sources));
    for (unsigned i = 0; i < CHAINS; i++)
        CHECK(chain(o, i));
    return work(o, size ? size : sizes->normal);
}

int main(int argc, char **argv)
{
    if (argc != 7 || (strcmp(argv[1], "software") && strcmp(argv[1], "physical"))) {
        fputs("Run this executable through the Silicross qualification launcher.\n", stderr);
        return 1;
    }
    bool physical = !strcmp(argv[1], "physical");
    const char *mode = argv[2];
    char *end = NULL;
    unsigned long size = strtoul(argv[3], &end, 10);
    if (*end || end == argv[3] || size > LANES ||
        (physical && strcmp(mode, "probe") && (strcmp(mode, "run") || (size != 32 && size != 64))))
        return 1;
    struct stat node = {0};
    struct objects o = {0};
    struct capabilities sizes = {0};
    bool ok = getuid() && getuid() == geteuid() && nodes(physical ? argv[6] : NULL, &node) &&
              instance(&o) && select_device(&o, physical ? &node : NULL, &sizes) &&
              exercise(&o, &sizes, mode, size, argv + 4);
    if (o.queue_owned) {
        /* After loss or timeout a driver may still own referenced objects.
         * Skip all Vulkan destruction and let process exit close the fd. */
        puts("ABORT queue-ownership-unresolved");
        return 2;
    }
    destroy(&o);
    const unsigned warnings = atomic_load(&o.validation.warnings);
    const unsigned errors = atomic_load(&o.validation.errors);
    const unsigned hazards = atomic_load(&o.validation.hazards);
    printf("VALIDATION %u %u %u\n", warnings, errors, hazards);
    const bool fault = !strcmp(mode, "validation");
    return !(ok && !warnings && errors == fault && hazards == fault);
}
