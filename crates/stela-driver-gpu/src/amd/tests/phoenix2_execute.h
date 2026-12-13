/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef STELA_PHOENIX2_EXECUTE_H
#define STELA_PHOENIX2_EXECUTE_H

#include <vulkan/vulkan.h>
#include "nir.h"

nir_shader *phoenix2_translate(const char *path, const nir_shader_compiler_options *nir_options,
                               unsigned buffer_count);
void phoenix2_dump(const char *label, const void *data, size_t size);
int phoenix2_dependent(VkPhysicalDevice physical, VkDevice device, uint32_t family,
                       PFN_vkGetDeviceProcAddr proc, PFN_vkGetPhysicalDeviceMemoryProperties memory_properties,
                       const nir_shader_compiler_options *options, unsigned wave,
                       const char *producer, const char *consumer);

void phoenix2_model_start(const char *fault, bool dependent);
int phoenix2_model_ioctl(int fd, unsigned long request, void *arg, int (*forward)(int, unsigned long, ...));
int phoenix2_execute(VkPhysicalDevice physical, VkDevice device, uint32_t family,
                     PFN_vkGetDeviceProcAddr proc, PFN_vkGetPhysicalDeviceMemoryProperties memory_properties,
                     const nir_shader_compiler_options *options, unsigned wave, const char *bitcode);
bool phoenix2_model_active(void);
bool phoenix2_model_finish(void);

#endif
