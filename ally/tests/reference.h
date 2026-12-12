/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

#define VK(expr)                                                               \
  do {                                                                         \
    VkResult status = (expr);                                                  \
    if (status != VK_SUCCESS) {                                                \
      fprintf(stderr, "%s returned %d\n", #expr, status);                      \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

void grid(VkPhysicalDevice, VkDevice, VkQueue, VkCommandPool, VkPipelineLayout,
          VkBuffer, const uint8_t *);
