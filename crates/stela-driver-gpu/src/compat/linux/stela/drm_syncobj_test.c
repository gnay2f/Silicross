// SPDX-License-Identifier: GPL-2.0-or-later
/* The pinned DRM syncobj and DMA-fence code, with a software fence producer. */
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>
#include <linux/dma-fence-chain.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/init_task.h>
#include <linux/sched/signal.h>
#include <linux/sync_file.h>
#include <linux/workqueue.h>
#include <stela/file.h>
#include <stela/linux.h>
#include <stela/page_test.h>
#include <stela/test.h>
#include "drm_internal.h"
/* Run the original stub-fence initcall explicitly in the component host. */
#include "dma-fence.c"

void dcache_init(void);
void stela_test_amdgpu_fence_pending(struct dma_fence *fence);
void stela_test_amdgpu_fence_completed(void);
void stela_test_amdgpu_fence_duplicate(void);
void stela_test_amdgpu_fence_missed(struct dma_fence *fence);

static const struct drm_driver driver = {
	.driver_features = DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
};
static struct drm_device device = {
	.driver = &driver, .driver_features = DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
};

static unsigned long user_copy(void *context, void *to, const void *from, size_t bytes)
{
	(void)context;
	if (!to || !from)
		return bytes;
	memcpy(to, from, bytes);
	return 0;
}

static s64 now_ns(void *context)
{
	(void)context;
	return 0;
}

static void timer_changed(void *context)
{
	(void)context;
}

/* Linux's file/credential component fixture also uses the original init_task. */
static struct task_struct second_task;
static struct task_struct *caller = &init_task;

struct task_struct *__wrap_stela_linux_current(void);
struct task_struct *__wrap_stela_linux_current(void)
{
	return caller;
}

static u32 create(struct drm_file *file, u32 flags)
{
	struct drm_syncobj_create args = { .flags = flags };
	assert(!drm_syncobj_create_ioctl(&device, &args, file) && args.handle);
	return args.handle;
}

static int destroy(struct drm_file *file, u32 handle)
{
	struct drm_syncobj_destroy args = { .handle = handle };
	return drm_syncobj_destroy_ioctl(&device, &args, file);
}

static void signal_point(struct drm_file *file, u32 handle, u64 point)
{
	struct drm_syncobj_timeline_array args = {
		.handles = (uintptr_t)&handle, .points = (uintptr_t)&point, .count_handles = 1,
	};
	assert(!drm_syncobj_timeline_signal_ioctl(&device, &args, file));
}

static u64 query(struct drm_file *file, u32 handle, u32 flags)
{
	u64 point = U64_MAX;
	struct drm_syncobj_timeline_array args = {
		.handles = (uintptr_t)&handle, .points = (uintptr_t)&point, .count_handles = 1,
		.flags = flags,
	};
	assert(!drm_syncobj_query_ioctl(&device, &args, file));
	return point;
}

static int wait_point(struct drm_file *file, u32 handle, u64 point, s64 timeout, u32 flags)
{
	struct drm_syncobj_timeline_wait args = {
		.handles = (uintptr_t)&handle, .points = (uintptr_t)&point, .count_handles = 1,
		.timeout_nsec = timeout, .flags = flags,
	};
	return drm_syncobj_timeline_wait_ioctl(&device, &args, file);
}

static const char *fence_name(struct dma_fence *fence)
{
	(void)fence;
	return "syncobj-fixture";
}

static const struct dma_fence_ops fence_ops = {
	.get_driver_name = fence_name, .get_timeline_name = fence_name,
};

static struct dma_fence pending;
static DEFINE_SPINLOCK(fence_lock);
static struct drm_syncobj *target;
static struct drm_file *waiting_file;
static u32 waiting_handle;
static void (*on_park)(void);
static unsigned int parks, wakes;
static struct work_struct *queued_work;

int __wrap_wake_up_process(struct task_struct *task);
int __wrap_wake_up_process(struct task_struct *task)
{
	assert(task == &init_task || task == &second_task);
	assert(READ_ONCE(task->__state) == TASK_INTERRUPTIBLE);
	WRITE_ONCE(task->__state, TASK_RUNNING);
	wakes++;
	return 1;
}

bool __wrap_queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work);
bool __wrap_queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work)
{
	(void)cpu;
	(void)queue;
	assert(!queued_work);
	queued_work = work;
	return true;
}

/* Interleave the software producer at the point where the real waiter has
 * armed its callbacks. No host CPU sleeps or GPU registers are involved. */
signed long __wrap_schedule_timeout(signed long timeout);
signed long __wrap_schedule_timeout(signed long timeout)
{
	assert(timeout > 0);
	parks++;
	if (on_park) {
		void (*deliver)(void) = on_park;
		on_park = NULL;
		deliver();
	}
	if (queued_work) {
		struct work_struct *work = queued_work;
		queued_work = NULL;
		work->func(work);
	}
	return 0;
}

static void attach(void)
{
	struct dma_fence_chain *chain = dma_fence_chain_alloc();
	assert(chain);
	drm_syncobj_add_point(target, chain, &pending, 11);
}

static void deliver(void)
{
	stela_test_amdgpu_fence_completed();
}

static void second_wait(void)
{
	caller = &second_task;
	on_park = deliver;
	assert(!wait_point(waiting_file, waiting_handle, 11, NSEC_PER_SEC,
			   DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
	caller = &init_task;
}

static void timeline(struct drm_file *creator, struct drm_file *receiver)
{
	u32 handle = create(creator, 0);
	const u32 submit = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
	assert(query(creator, handle, 0) == 0);
	signal_point(creator, handle, 5);
	signal_point(creator, handle, 7);
	assert(query(creator, handle, 0) == 7);
	assert(!wait_point(creator, handle, 5, 0, submit));
	assert(wait_point(creator, handle, 11, 0, submit) == -ETIME);
	assert(wait_point(creator, handle, 11, 0, 0) == -EINVAL);
	assert(wait_point(receiver, handle, 7, 0, submit) == -ENOENT);

	struct drm_syncobj_handle export = { .handle = handle, .fd = -1 };
	struct drm_syncobj_handle import = { .fd = -1 };
	assert(drm_syncobj_fd_to_handle_ioctl(&device, &import, receiver) == -EINVAL);
	assert(!drm_syncobj_handle_to_fd_ioctl(&device, &export, creator) && export.fd >= 0);
	import.fd = export.fd;
	assert(!drm_syncobj_fd_to_handle_ioctl(&device, &import, receiver));
	stela_linux_fd_close(export.fd);
	assert(!destroy(creator, handle));
	assert(destroy(creator, handle) == -EINVAL);
	assert(query(receiver, import.handle, 0) == 7);

	target = drm_syncobj_find(receiver, import.handle);
	assert(target);
	dma_fence_init(&pending, &fence_ops, &fence_lock, dma_fence_context_alloc(1), 1);
	stela_test_amdgpu_fence_pending(&pending);
	on_park = attach;
	assert(wait_point(receiver, import.handle, 11, NSEC_PER_SEC, submit) == -ETIME);
	assert(parks == 1 && wakes == 1 && !on_park);
	assert(query(receiver, import.handle, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) == 11);
	assert(query(receiver, import.handle, 0) == 7);
	assert(!wait_point(receiver, import.handle, 11, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE));
	set_tsk_thread_flag(current, TIF_SIGPENDING);
	assert(wait_point(receiver, import.handle, 11, NSEC_PER_SEC, submit) == -ERESTARTSYS);
	clear_tsk_thread_flag(current, TIF_SIGPENDING);
	assert(parks == 1);
	assert(wait_point(receiver, import.handle, 11, NSEC_PER_SEC, submit) == -ETIME);
	assert(parks == 2);
	waiting_file = receiver;
	waiting_handle = import.handle;
	on_park = second_wait;
	assert(!wait_point(receiver, import.handle, 11, NSEC_PER_SEC, submit));
	assert(parks == 4 && wakes == 3 && !on_park);
	stela_test_amdgpu_fence_duplicate();
	assert(!wait_point(receiver, import.handle, 11, 0, submit));
	assert(query(receiver, import.handle, 0) == 11 && parks == 4 && wakes == 3);
	static struct dma_fence missed;
	dma_fence_init(&missed, &fence_ops, &fence_lock, dma_fence_context_alloc(1), 1);
	stela_test_amdgpu_fence_missed(&missed);
	assert(!destroy(receiver, import.handle));
	drm_syncobj_put(target);
	/* The fixture keeps its original reference to the static producer. */
}

static void binary(struct drm_file *file)
{
	u32 handle = create(file, 0);
	struct drm_syncobj_wait wait = {
		.handles = (uintptr_t)&handle, .count_handles = 1,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
	};
	assert(drm_syncobj_wait_ioctl(&device, &wait, file) == -ETIME);
	u32 source = create(file, DRM_SYNCOBJ_CREATE_SIGNALED);
	struct drm_syncobj_handle sync = {
		.handle = source, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1,
	};
	assert(!drm_syncobj_handle_to_fd_ioctl(&device, &sync, file) && sync.fd >= 0);
	sync.handle = handle;
	sync.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
	assert(!drm_syncobj_fd_to_handle_ioctl(&device, &sync, file));
	stela_linux_fd_close(sync.fd);
	assert(!destroy(file, source));
	assert(!drm_syncobj_wait_ioctl(&device, &wait, file));
	struct drm_syncobj_array reset = { .handles = (uintptr_t)&handle, .count_handles = 1 };
	assert(!drm_syncobj_reset_ioctl(&device, &reset, file));
	assert(drm_syncobj_wait_ioctl(&device, &wait, file) == -ETIME);
	assert(!drm_syncobj_signal_ioctl(&device, &reset, file));
	assert(!drm_syncobj_wait_ioctl(&device, &wait, file));

	/* A satisfied syncobj wait does not certify success or engine stop.
	 * The errno stays on the underlying fence. */
	static struct dma_fence failed;
	dma_fence_init(&failed, &fence_ops, &fence_lock, dma_fence_context_alloc(1), 1);
	struct drm_syncobj *syncobj = drm_syncobj_find(file, handle);
	assert(syncobj);
	drm_syncobj_replace_fence(syncobj, &failed);
	drm_syncobj_put(syncobj);
	dma_fence_set_error(&failed, -EIO);
	assert(drm_syncobj_wait_ioctl(&device, &wait, file) == -ETIME);
	dma_fence_signal(&failed);
	assert(dma_fence_get_status(&failed) == -EIO);
	assert(!drm_syncobj_wait_ioctl(&device, &wait, file));
	/* drm_file release owns the last handle. */
}

int main(void)
{
	static const struct stela_linux_services services = {
		.now_ns = now_ns, .timer_changed = timer_changed,
		.copy_from_user = user_copy, .copy_to_user = user_copy,
	};
	static const struct stela_linux_owner owner = { .services = &services };
	static struct drm_file creator, receiver;
	stela_linux_enter(&owner);
	stela_test_register_pages();
	assert(!dma_fence_init_stub());
	radix_tree_init();
	vfs_caches_init_early();
	dcache_init();
	inode_init();
	files_init();
	drm_syncobj_open(&creator);
	drm_syncobj_open(&receiver);
	timeline(&creator, &receiver);
	binary(&creator);
	drm_syncobj_release(&receiver);
	drm_syncobj_release(&creator);
	stela_linux_exit();
	return 0;
}
