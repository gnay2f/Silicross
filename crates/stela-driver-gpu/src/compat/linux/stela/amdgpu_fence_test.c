// SPDX-License-Identifier: GPL-2.0-or-later
/* Drive AMDGPU's real fence retirement from a software writeback word. */
#include <stela/linux.h>
#include <stela/test.h>
#include <stela/timer.h>
#include "amdgpu.h"

static struct device parent = { .init_name = "phase3c-ring" };
static struct amdgpu_device gpu;
static struct amdgpu_ring ring;
static __le32 writeback;

void stela_test_amdgpu_fence_pending(struct dma_fence *fence);
void stela_test_amdgpu_fence_completed(void);
void stela_test_amdgpu_fence_duplicate(void);
void stela_test_amdgpu_fence_missed(struct dma_fence *fence);

/* The stand-alone component host supplies caller identity, while the
 * ordinary hosted workqueue test checks the original service provenance. */
void __wrap_stela_linux_timer_queue_current(void);
void __wrap_stela_linux_timer_queue_current(void)
{
	stela_linux_owner();
}

void stela_test_amdgpu_fence_pending(struct dma_fence *fence)
{
	gpu.ddev.dev = &parent;
	gpu.dev = &parent;
	ring.adev = &gpu;
	ring.num_hw_submission = 2;
	assert(!amdgpu_fence_driver_init_ring(&ring));
	ring.fence_drv.cpu_addr = &writeback;
	ring.fence_drv.sync_seq = 1;
	ring.fence_drv.fences[1] = dma_fence_get(fence);
	assert(!amdgpu_fence_process(&ring));
	assert(ring.fence_drv.fences[1] == fence && !dma_fence_is_signaled(fence));
}

void stela_test_amdgpu_fence_completed(void)
{
	WRITE_ONCE(writeback, cpu_to_le32(1));
	assert(amdgpu_fence_process(&ring));
	assert(!ring.fence_drv.fences[1]);
}

void stela_test_amdgpu_fence_duplicate(void)
{
	assert(!amdgpu_fence_process(&ring));
	assert(!ring.fence_drv.fences[1]);
}

void stela_test_amdgpu_fence_missed(struct dma_fence *fence)
{
	struct timer_list *timer = &ring.fence_drv.fallback_timer;
	ring.fence_drv.sync_seq = 2;
	ring.fence_drv.fences[2] = dma_fence_get(fence);
	assert(!mod_timer(timer, jiffies + 1));
	WRITE_ONCE(writeback, cpu_to_le32(2));
	assert(!dma_fence_is_signaled(fence));
	/* The software timer owner dequeues the expiry before its callback. */
	assert(timer_delete(timer) == 1);
	timer->function(timer);
	assert(dma_fence_is_signaled(fence) && !ring.fence_drv.fences[2]);
	assert(!timer_shutdown_sync(timer));
	kfree(ring.fence_drv.fences);
}
