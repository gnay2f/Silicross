/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The pinned Mesa shim records Phoenix1. Model the Ally's Phoenix2 using
 * that record and the PCI, GC, CU and memory measurements in ally/evidence.
 * Firmware versions and unmeasured DRM properties remain fixture values. */
#include <string.h>
#include <unistd.h>

#define drm_shim_driver_init mesa_amdgpu_shim_init
void mesa_amdgpu_shim_init(void);
#include "amd/drm-shim/amdgpu_noop_drm_shim.c"
#undef drm_shim_driver_init

void drm_shim_driver_init(void);
static struct amdgpu_device phoenix2;
static ioctl_fn_t phoenix2_ioctls[ARRAY_SIZE(amdgpu_ioctls)];

/* Linux limits these replies to return_size. The Metal opener uses the
 * kernel driver's short family and fusion queries against the same node. */
static int phoenix2_info(int fd, unsigned long request, void *arg)
{
   const struct drm_amdgpu_info *info = arg;
   struct drm_amdgpu_info_device device;
   struct drm_amdgpu_memory_info memory;
   switch (info->query) {
   case AMDGPU_INFO_DEV_INFO:
      amdgpu_info_dev_info(&device);
      memcpy((void *)(uintptr_t)info->return_pointer, &device,
             MIN2(info->return_size, sizeof(device)));
      return 0;
   case AMDGPU_INFO_MEMORY:
      amdgpu_info_memory(&memory);
      memcpy((void *)(uintptr_t)info->return_pointer, &memory,
             MIN2(info->return_size, sizeof(memory)));
      return 0;
   default:
      return amdgpu_ioctl_info(fd, request, arg);
   }
}

/* Checked before RADV is opened so a missing preload fails the test. */
__attribute__((visibility("default"))) bool stela_amdgpu_test_shim(void);
bool stela_amdgpu_test_shim(void)
{
   return true;
}

void drm_shim_driver_init(void)
{
   const char *id = os_get_option("AMDGPU_GPU_ID");
   if (!id || strcmp(id, "phoenix2")) {
      mesa_amdgpu_shim_init();
      return;
   }

   drm_shim_amdgpu_select_device("phoenix");
   phoenix2 = *amdgpu_dev;
   phoenix2.name = id;
   phoenix2.radeon_family = CHIP_PHOENIX2;
   phoenix2.dev.device_id = 0x15c8;
   phoenix2.dev.pci_rev = 0xc9;
   /* soc21 uses the internal revision plus 0x80 for GC 11.0.4. */
   phoenix2.dev.external_rev = 0x80 + phoenix2.dev.chip_rev;
   phoenix2.dev.cu_active_number = 4;
   phoenix2.dev.cu_bitmap[0][0] = 0x3;
   phoenix2.dev.cu_bitmap[0][1] = 0x3;
   phoenix2.hw_ip_gfx.ip_discovery_version = 0xb0004;
   phoenix2.hw_ip_compute.ip_discovery_version = 0xb0004;
   phoenix2.mem.vram = (struct drm_amdgpu_heap_info){
      .total_heap_size = 536870912, .usable_heap_size = 536870912,
      .max_allocation = 536870912,
   };
   phoenix2.mem.cpu_accessible_vram = phoenix2.mem.vram;
   phoenix2.mem.gtt = (struct drm_amdgpu_heap_info){
      .total_heap_size = 7952363520, .usable_heap_size = 7952363520,
      .max_allocation = 7952363520,
   };
   amdgpu_dev = &phoenix2;
   memcpy(phoenix2_ioctls, amdgpu_ioctls, sizeof(phoenix2_ioctls));
   phoenix2_ioctls[DRM_AMDGPU_INFO] = phoenix2_info;
   shim_device.driver_ioctls = phoenix2_ioctls;
   shim_device.driver_ioctl_count = ARRAY_SIZE(amdgpu_ioctls);
   shim_device.version_major = 3;
   shim_device.version_minor = 54;
   shim_device.version_patchlevel = 0;
   drm_shim_pci_device_setup(0x1002, 0x15c8, "0000:04:00.0", "amdgpu");
}

/* Give the execution model access only to real backing bytes of a shim BO.
 * Neither the numeric GEM handle nor a synthetic VA is a host pointer. */
__attribute__((visibility("default"))) bool
stela_phoenix2_bo_io(int fd, uint32_t handle, uint64_t offset, void *bytes, size_t size, bool write);
bool
stela_phoenix2_bo_io(int fd, uint32_t handle, uint64_t offset, void *bytes, size_t size, bool write)
{
   struct shim_fd *file = drm_shim_fd_lookup(fd);
   if (!file || amdgpu_dev != &phoenix2)
      return false;
   struct shim_bo *bo = drm_shim_bo_lookup(file, handle);
   if (!bo)
      return false;
   bool ok = offset <= bo->size && size <= bo->size - offset;
   if (ok) {
      ssize_t done = write ? pwrite(shim_device.mem_fd, bytes, size, bo->mem_addr + offset)
                           : pread(shim_device.mem_fd, bytes, size, bo->mem_addr + offset);
      ok = done >= 0 && (size_t)done == size;
   }
   drm_shim_bo_put(bo);
   return ok;
}
