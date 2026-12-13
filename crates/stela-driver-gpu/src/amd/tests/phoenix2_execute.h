/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef STELA_PHOENIX2_EXECUTE_H
#define STELA_PHOENIX2_EXECUTE_H

#include <vulkan/vulkan.h>
#include "nir.h"

void phoenix2_model_start(const char *fault);
int phoenix2_model_ioctl(int fd, unsigned long request, void *arg, int (*forward)(int, unsigned long, ...));
int phoenix2_execute(VkPhysicalDevice physical, VkDevice device, uint32_t family,
                     PFN_vkGetDeviceProcAddr proc, PFN_vkGetPhysicalDeviceMemoryProperties memory_properties,
                     const nir_shader_compiler_options *options, unsigned wave, const char *bitcode);
bool phoenix2_model_active(void);
bool phoenix2_model_finish(void);

#endif
