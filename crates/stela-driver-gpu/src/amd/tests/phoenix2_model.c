/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bounded model of the AMDGPU UAPI used by one synthetic compute dispatch. */
#include "phoenix2_execute.h"
#include "phoenix2_model.h"
#include "amd/common/sid.h"
#include "amdgfxregs.h"
#include "drm-uapi/amdgpu_drm.h"
#include "drm-uapi/drm.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern bool stela_phoenix2_bo_io(int, uint32_t, uint64_t, void *, size_t, bool) __attribute__((weak));

enum { MAX_BOS = 256, MAX_VAS = 512, MAX_SYNC = 128, MAX_SIGNALS = 8 };

struct mapping {
   uint64_t base, offset, size;
   uint32_t handle, flags;
};

struct bo {
   uint64_t size, mmap_offset;
   void *mapping;
   size_t map_size;
   int fd;
   bool mappable, vm_local;
};

struct sync {
   uint32_t handle;
   uint64_t point;
   bool binary;
};

struct residency {
   const struct drm_amdgpu_bo_list_entry *list;
   unsigned count;
};

static const char *const faults[] = {
    "none",       "submit", "incomplete", "metadata",  "range",
    "allocation", "fence",  "sync",       "interrupt", "readback",
};
static struct {
   bool active, allocating, armed, hit, inconsistent;
   enum phoenix2_fault fault;
   struct phoenix2_dispatch dispatch;
   struct bo bos[MAX_BOS];
   struct mapping vas[MAX_VAS];
   struct sync syncs[MAX_SYNC];
   uint32_t next_sync;
   unsigned allocated, closed, mapped, unmapped, cpu_mapped, cpu_unmapped;
   unsigned created, destroyed, submissions, completed, canceled;
   bool pending;
   int fd;
   struct mapping output;
   uint32_t output_words[PHOENIX2_LANES];
   struct drm_amdgpu_cs_chunk_syncobj signals[MAX_SIGNALS];
   unsigned signal_count;
} model;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

#define RECORD(condition)                                                                                    \
   do {                                                                                                      \
      if (!(condition)) {                                                                                    \
         fprintf(stderr, "Phoenix2 model %s:%d: %s\n", __func__, __LINE__, #condition);                      \
         model.inconsistent = true;                                                                          \
      }                                                                                                      \
   } while (0)

void phoenix2_model_start(const char *name)
{
   for (unsigned i = 0; i < ARRAY_SIZE(faults); i++) {
      if (!strcmp(name, faults[i]) && stela_phoenix2_bo_io) {
         model.active = true;
         model.fault = i;
         return;
      }
   }
   fputs("Phoenix2 model requires its shim and a known scenario\n", stderr);
   exit(1);
}

bool phoenix2_model_active(void) { return model.active; }

enum phoenix2_fault phoenix2_fault(void) { return model.fault; }

void phoenix2_model_arm(const struct phoenix2_dispatch *dispatch)
{
   pthread_mutex_lock(&lock);
   model.dispatch = *dispatch;
   model.armed = true;
   pthread_mutex_unlock(&lock);
}

void phoenix2_model_allocation_phase(bool active)
{
   pthread_mutex_lock(&lock);
   model.allocating = active;
   pthread_mutex_unlock(&lock);
}

static int failure(int error)
{
   errno = error;
   return -1;
}

static bool range(uint64_t address, uint64_t length, uint64_t base, uint64_t extent)
{
   return address >= base && address - base <= extent && length <= extent - (address - base);
}

static bool resident(const struct residency *resident_bos, uint32_t handle)
{
   for (unsigned i = 0; i < resident_bos->count; i++)
      if (resident_bos->list[i].bo_handle == handle)
         return true;
   return false;
}

static struct mapping resolve(const struct residency *resident_bos, uint64_t address, size_t size,
                              unsigned permission)
{
   for (unsigned i = 0; i < MAX_VAS; i++) {
      const struct mapping *va = &model.vas[i];
      if (va->handle && (va->flags & permission) == permission && range(address, size, va->base, va->size) &&
          (resident(resident_bos, va->handle) || model.bos[va->handle].vm_local))
         return (struct mapping){.handle = va->handle, .offset = va->offset + address - va->base};
   }
   return (struct mapping){0};
}

static void va_update(const struct drm_amdgpu_gem_va *arg)
{
   if (arg->operation == AMDGPU_VA_OP_UNMAP) {
      for (unsigned i = 0; i < MAX_VAS; i++) {
         struct mapping *va = &model.vas[i];
         if (va->handle == arg->handle && va->base == arg->va_address) {
            *va = (struct mapping){0};
            model.unmapped++;
            return;
         }
      }
      RECORD(false);
   } else if (arg->operation == AMDGPU_VA_OP_MAP) {
      if (!arg->handle || arg->handle >= MAX_BOS || !arg->map_size ||
          arg->map_size > UINT64_MAX - arg->va_address ||
          !range(arg->offset_in_bo, arg->map_size, 0, model.bos[arg->handle].size)) {
         RECORD(false);
         return;
      }
      unsigned slot = MAX_VAS;
      for (unsigned i = 0; i < MAX_VAS; i++) {
         const struct mapping *va = &model.vas[i];
         if (!va->handle) {
            slot = i;
         } else if (arg->va_address < va->base + va->size && va->base < arg->va_address + arg->map_size) {
            RECORD(false);
            return;
         }
      }
      if (slot < MAX_VAS) {
         model.vas[slot] = (struct mapping){
             arg->va_address, arg->offset_in_bo, arg->map_size, arg->handle, arg->flags,
         };
         model.mapped++;
      } else {
         RECORD(false);
      }
   } else {
      RECORD(false);
   }
}

static struct sync *sync_lookup(uint32_t handle)
{
   for (unsigned i = 0; handle && i < MAX_SYNC; i++)
      if (model.syncs[i].handle == handle)
         return &model.syncs[i];
   return NULL;
}

static bool is_signaled(const struct sync *entry, uint64_t point)
{
   return entry && (point ? entry->point >= point : entry->binary);
}

static bool complete(void)
{
   if (!model.pending)
      return false;
   if (model.fault == PHOENIX2_READBACK)
      model.output_words[0] ^= 1;
   if (!stela_phoenix2_bo_io(model.fd, model.output.handle, model.output.offset, model.output_words,
                             sizeof(model.output_words), true))
      return false;
   for (unsigned i = 0; i < model.signal_count; i++) {
      const struct drm_amdgpu_cs_chunk_syncobj *signal = &model.signals[i];
      struct sync *entry = sync_lookup(signal->handle);
      if (!entry)
         return false;
      if (signal->point)
         entry->point = MAX2(entry->point, signal->point);
      else
         entry->binary = true;
   }
   model.completed++;
   model.pending = false;
   return true;
}

static int wait_for(unsigned count, const uint32_t *handles, const uint64_t *points, bool all,
                    uint32_t *first)
{
   if (!count || count > MAX_SYNC || !handles)
      return failure(EINVAL);
   bool job = false;
   for (unsigned i = 0; i < count; i++) {
      if (!sync_lookup(handles[i]))
         return failure(EINVAL);
      for (unsigned j = 0; model.pending && j < model.signal_count; j++)
         job |= handles[i] == model.signals[j].handle;
   }
   if (job) {
      switch (model.fault) {
      case PHOENIX2_INCOMPLETE:
         model.hit = true;
         return failure(ETIME);
      case PHOENIX2_FENCE:
         model.hit = true;
         return failure(EIO);
      case PHOENIX2_INTERRUPT:
         /* drmIoctl retries EINTR. Once interrupted, this fixture closes
          * the completion gate on the retry instead of publishing data. */
         if (!model.hit) {
            model.hit = true;
            return failure(EINTR);
         }
         return failure(ECANCELED);
      default:
         if (!complete())
            return failure(EIO);
      }
   }
   unsigned ready = 0;
   for (unsigned i = 0; i < count; i++) {
      if (is_signaled(sync_lookup(handles[i]), points ? points[i] : 0)) {
         if (!ready)
            *first = i;
         ready++;
      }
   }
   return (all ? ready == count : ready > 0) ? 0 : failure(ETIME);
}

/* Follow the winsys's resident chained IBs, with a fixed depth and extent.
 * No privileged packet or real GPU operation is issued. */
struct pm4 {
   uint32_t registers[1024];
   bool written[1024];
};

static int dispatch_packets(int fd, const struct residency *bos, uint64_t address, unsigned bytes,
                            struct pm4 *state, const struct phoenix2_dispatch *d, unsigned depth)
{
   uint32_t ib[4096];
   const struct mapping at = resolve(bos, address, bytes, AMDGPU_VM_PAGE_READABLE);
   if (depth == 4 || !at.handle || (address & 3) || !bytes || bytes % 4 || bytes > sizeof(ib) ||
       !stela_phoenix2_bo_io(fd, at.handle, at.offset, ib, bytes, false))
      return -EINVAL;

   uint32_t *registers = state->registers;
   bool *written = state->written;
   const unsigned length = bytes / 4;
   int found = 0;
   for (unsigned i = 0; i < length;) {
      uint32_t header = ib[i++];
      if (header == PKT2_NOP_PAD || header == PKT3_NOP_PAD)
         continue;
      unsigned words = ((header >> 16) & 0x3fff) + 1;
      unsigned op = (header >> 8) & 0xff;
      if ((header >> 30) != 3 || words > length - i)
         return -EINVAL;
      if (op == PKT3_SET_SH_REG || op == PKT3_SET_SH_REG_INDEX) {
         const unsigned reg = ib[i] & 0xffff;
         if (reg >= ARRAY_SIZE(state->registers) || words - 1 > ARRAY_SIZE(state->registers) - reg)
            return -EINVAL;
         for (unsigned j = 1; j < words; j++) {
            registers[reg + j - 1] = ib[i + j];
            written[reg + j - 1] = true;
         }
      } else if (op == PKT3_DISPATCH_DIRECT) {
         unsigned pgm = (R_00B830_COMPUTE_PGM_LO - SI_SH_REG_OFFSET) / 4;
         unsigned x = (R_00B81C_COMPUTE_NUM_THREAD_X - SI_SH_REG_OFFSET) / 4;
         unsigned y = x + 1, z = x + 2;
         if (words != 4 || ib[i] != 1 || ib[i + 1] != 1 || ib[i + 2] != 1 ||
             !G_00B800_COMPUTE_SHADER_EN(ib[i + 3]) || G_00B800_CS_W32_EN(ib[i + 3]) != (d->wave == 32) ||
             !written[pgm] ||
             ((uint64_t)registers[pgm] << 8 | (uint64_t)registers[pgm + 1] << 40) !=
                 (d->code_va & UINT64_C(0xffffffffffff)) ||
             !written[x] || !written[y] || !written[z] || registers[x] != PHOENIX2_LANES ||
             registers[y] != 1 || registers[z] != 1 || d->push_sgpr >= ARRAY_SIZE(state->registers) - 1 ||
             !written[d->push_sgpr] || !written[d->push_sgpr + 1]) {
            fprintf(stderr, "Phoenix2 dispatch metadata did not match its pipeline\n");

            return -EINVAL;
         }
         const uint64_t argument = registers[d->push_sgpr] | (uint64_t)registers[d->push_sgpr + 1] << 32;
         if (!range(argument, PHOENIX2_BYTES, d->buffer_va, PHOENIX2_BYTES))
            return -ERANGE;
         found++;
      } else if (op == PKT3_INDIRECT_BUFFER) {
         if (words != 3)
            return -EINVAL;
         uint64_t target = ib[i] | (uint64_t)ib[i + 1] << 32;
         int nested = dispatch_packets(fd, bos, target, G_3F3_IB_SIZE(ib[i + 2]) * 4, state, d, depth + 1);
         if (nested < 0)
            return nested;
         found += nested;
         if (G_3F3_CHAIN(ib[i + 2])) {
            if (i + words != length)
               return -EINVAL;
            break;
         }
      } else if (op == PKT3_DMA_DATA) {
         /* RADV's GFX11 shader prefetch reads resident code into L2.
          * The hosted model admits no destination or DMA copy. */
         if (words != 6 || G_501_DST_SEL(ib[i]) != V_501_DST_NOWHERE ||
             G_501_SRC_SEL(ib[i]) != V_501_SRC_ADDR_USING_L2 || G_501_SRC_INDIRECT(ib[i]))
            return -EINVAL;
         const uint64_t source = ib[i + 1] | (uint64_t)ib[i + 2] << 32;
         const unsigned span = G_506_BYTE_COUNT(ib[i + 5]);
         if (!span || !resolve(bos, source, span, AMDGPU_VM_PAGE_EXECUTABLE).handle)
            return -EINVAL;
      } else {
         /* These packets are setup, cache or bookkeeping for the bounded
          * compute case. Their device-side effects are outside this model. */
         switch (op) {
         case PKT3_NOP:
         case PKT3_CONTEXT_CONTROL:
         case PKT3_WRITE_DATA:
         case PKT3_EVENT_WRITE:
         case PKT3_RELEASE_MEM:
         case PKT3_ACQUIRE_MEM:
         case PKT3_SET_CONTEXT_REG:
         case PKT3_SET_UCONFIG_REG:
            break;
         default:
            fprintf(stderr, "Phoenix2 unsupported packet opcode %#x\n", op);
            return -EINVAL;
         }
      }
      i += words;
   }
   return found;
}

static int submit(int fd, union drm_amdgpu_cs *request)
{
   model.submissions++;
   if (model.fault == PHOENIX2_SUBMIT) {
      model.hit = true;
      return failure(EINVAL);
   }
   const struct phoenix2_dispatch *d = &model.dispatch;
   if (d->wave != 32 && d->wave != 64) {
      model.hit = model.fault == PHOENIX2_METADATA;
      return failure(EINVAL);
   }
   const uint64_t *chunks = (const void *)(uintptr_t)request->in.chunks;
   if (!chunks || !request->in.num_chunks || request->in.num_chunks > 32 || model.pending)
      return failure(EINVAL);
   struct residency bo_list = {0};
   const struct drm_amdgpu_cs_chunk_ib *ibs[8];
   unsigned ib_count = 0, signals = 0;
   bool dependency = false;
   for (unsigned i = 0; i < request->in.num_chunks; i++) {
      const struct drm_amdgpu_cs_chunk *chunk = (const void *)(uintptr_t)chunks[i];
      if (!chunk || !chunk->chunk_data || !chunk->length_dw || chunk->length_dw > 256)
         return failure(EINVAL);
      const void *data = (const void *)(uintptr_t)chunk->chunk_data;
      size_t bytes = chunk->length_dw * 4;
      switch (chunk->chunk_id) {
      case AMDGPU_CHUNK_ID_BO_HANDLES: {
         const struct drm_amdgpu_bo_list_in *list = data;
         if (bytes != sizeof(*list) || bo_list.list || !list->bo_info_ptr || !list->bo_number ||
             list->bo_number > MAX_BOS || list->bo_info_size != sizeof(*bo_list.list))
            return failure(EINVAL);
         bo_list = (struct residency){(const void *)(uintptr_t)list->bo_info_ptr, list->bo_number};
         break;
      }
      case AMDGPU_CHUNK_ID_IB:
         if (bytes != sizeof(*ibs[0]) || ib_count == ARRAY_SIZE(ibs))
            return failure(EINVAL);
         ibs[ib_count++] = data;
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT: {
         const struct drm_amdgpu_cs_chunk_syncobj *waits = data;
         if (bytes % sizeof(*waits))
            return failure(EINVAL);
         for (unsigned j = 0; j < bytes / sizeof(*waits); j++) {
            uint64_t point = waits[j].point;
            if (point == 5 && model.fault == PHOENIX2_SYNC)
               point++;
            if (!is_signaled(sync_lookup(waits[j].handle), point)) {
               model.hit = model.fault == PHOENIX2_SYNC && waits[j].point == 5;
               return failure(EINVAL);
            }
            dependency |= point == 5;
         }
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_OUT:
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL: {
         unsigned stride = chunk->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_OUT
                               ? sizeof(struct drm_amdgpu_cs_chunk_sem)
                               : sizeof(struct drm_amdgpu_cs_chunk_syncobj);
         if (bytes % stride || bytes / stride > MAX_SIGNALS - signals)
            return failure(EINVAL);
         for (unsigned j = 0; j < bytes / stride; j++) {
            struct drm_amdgpu_cs_chunk_syncobj signal = {0};
            memcpy(&signal, (const uint8_t *)data + j * stride, stride);
            if (!sync_lookup(signal.handle))
               return failure(EINVAL);
            model.signals[signals++] = signal;
         }
         break;
      }
      case AMDGPU_CHUNK_ID_FENCE:
         /* Userspace fence backing is separate from the observed syncobj. */
         if (bytes != sizeof(struct drm_amdgpu_cs_chunk_fence))
            return failure(EINVAL);
         break;
      default:
         fprintf(stderr, "Phoenix2 unsupported CS chunk %u\n", chunk->chunk_id);
         return failure(EINVAL);
      }
   }
   if (!ib_count || !bo_list.list || !signals || !dependency) {
      fprintf(stderr, "Phoenix2 CS incomplete ib=%u bo=%u signal=%u dependency=%d\n", ib_count, bo_list.count,
              signals, dependency);
      return failure(EINVAL);
   }

   unsigned dispatches = 0;
   struct pm4 state = {0};
   for (unsigned i = 0; i < ib_count; i++) {
      const struct drm_amdgpu_cs_chunk_ib *ib = ibs[i];
      if (ib->ip_type != AMDGPU_HW_IP_GFX && ib->ip_type != AMDGPU_HW_IP_COMPUTE)
         return failure(EINVAL);
      int found = dispatch_packets(fd, &bo_list, ib->va_start, ib->ib_bytes, &state, d, 0);
      if (found < 0) {
         model.hit = found == -ERANGE && model.fault == PHOENIX2_RANGE;
         return failure(-found);
      }
      if (found && (ib->flags & AMDGPU_IB_FLAG_PREAMBLE))
         return failure(EINVAL);
      dispatches += found;
   }
   uint8_t code[PHOENIX2_MAX_CODE];
   const struct mapping shader = resolve(&bo_list, d->code_va, d->code_size, AMDGPU_VM_PAGE_EXECUTABLE);
   const struct mapping output =
       resolve(&bo_list, d->buffer_va, PHOENIX2_BYTES, AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE);

   if (dispatches != 1 || !shader.handle || !output.handle || !model.bos[output.handle].mapping ||
       !range(output.offset, PHOENIX2_BYTES, 0, model.bos[output.handle].map_size) || !d->code_size ||
       d->code_size > sizeof(code)) {
      fprintf(stderr,
              "Phoenix2 dispatch memory admission failed (dispatches=%u shader=%u output=%u map=%u)\n",
              dispatches, shader.handle, output.handle, model.bos[output.handle].mapping != NULL);
      return failure(EINVAL);
   }
   if (!stela_phoenix2_bo_io(fd, shader.handle, shader.offset, code, d->code_size, false) ||
       memcmp(code, d->code, d->code_size)) {
      fprintf(stderr, "Phoenix2 uploaded code does not match the pipeline\n");
      return failure(EINVAL);
   }
   if (!stela_phoenix2_bo_io(fd, output.handle, output.offset, model.output_words, sizeof(model.output_words),
                             false) ||
       !phoenix2_run_isa(code, d->code_size, d->wave, d->buffer_va, model.output_words)) {
      fprintf(stderr, "Phoenix2 CPU interpretation refused the submitted shader\n");
      return failure(EINVAL);
   }

   model.pending = true;
   model.output = output;
   model.fd = fd;
   model.signal_count = signals;
   model.hit |= model.fault == PHOENIX2_READBACK;
   request->out.handle = model.submissions;
   return 0;
}

static int ioctl_under_lock(int fd, unsigned long request, void *arg, int (*forward)(int, unsigned long, ...))
{
   if (request == DRM_IOCTL_AMDGPU_CS && model.armed)
      return submit(fd, arg);
   if (request == DRM_IOCTL_SYNCOBJ_WAIT) {
      struct drm_syncobj_wait *wait = arg;
      return wait_for(wait->count_handles, (const void *)(uintptr_t)wait->handles, NULL,
                      wait->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wait->first_signaled);
   }
   if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
      struct drm_syncobj_timeline_wait *wait = arg;
      return wait_for(wait->count_handles, (const void *)(uintptr_t)wait->handles,
                      (const void *)(uintptr_t)wait->points, wait->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
                      &wait->first_signaled);
   }
   if (request == DRM_IOCTL_AMDGPU_GEM_CREATE && model.allocating && model.fault == PHOENIX2_ALLOCATE) {
      model.hit = true;
      return failure(ENOMEM);
   }

   if (request == DRM_IOCTL_SYNCOBJ_CREATE) {
      struct drm_syncobj_create *create = arg;
      unsigned slot = 0;
      while (slot < MAX_SYNC && model.syncs[slot].handle)
         slot++;
      if (slot == MAX_SYNC || model.next_sync == UINT32_MAX)
         return failure(ENOMEM);
      create->handle = ++model.next_sync;
      model.syncs[slot] = (struct sync){.handle = create->handle,
                                        .binary = (create->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0};
      model.created++;
      return 0;
   }
   if (request == DRM_IOCTL_SYNCOBJ_QUERY) {
      struct drm_syncobj_timeline_array *array = arg;
      const uint32_t *handles = (const void *)(uintptr_t)array->handles;
      uint64_t *points = (void *)(uintptr_t)array->points;
      if (array->count_handles > MAX_SYNC || !handles || !points)
         return failure(EINVAL);
      for (unsigned i = 0; i < array->count_handles; i++) {
         const struct sync *entry = sync_lookup(handles[i]);
         if (!entry)
            return failure(EINVAL);
         points[i] = entry->point;
      }
      return 0;
   }
   uint64_t size = 0, create_flags = 0;
   if (request == DRM_IOCTL_AMDGPU_GEM_CREATE) {
      const union drm_amdgpu_gem_create *create = arg;
      size = create->in.bo_size;
      create_flags = create->in.domain_flags;
   }
   uint32_t mmap_handle =
       request == DRM_IOCTL_AMDGPU_GEM_MMAP ? ((const union drm_amdgpu_gem_mmap *)arg)->in.handle : 0;
   int result = forward(fd, request, arg);
   if (result)
      return result;
   /* libdrm also sends the original, shorter GEM_VA request. Its fixed
    * prefix through map_size has the same layout as the current UAPI. */
   if (_IOC_TYPE(request) == DRM_IOCTL_BASE && _IOC_NR(request) == _IOC_NR(DRM_IOCTL_AMDGPU_GEM_VA)) {
      if (_IOC_SIZE(request) < offsetof(struct drm_amdgpu_gem_va, vm_timeline_point))
         return failure(EINVAL);
      va_update(arg);
      return 0;
   }
   switch (request) {
   case DRM_IOCTL_AMDGPU_GEM_CREATE: {
      const uint32_t handle = ((const union drm_amdgpu_gem_create *)arg)->out.handle;
      if (handle && handle < MAX_BOS && !model.bos[handle].size && size) {
         const uint64_t page = getpagesize();
         model.bos[handle] = (struct bo){
             .size = (size + page - 1) & ~(page - 1),
             .fd = fd,
             .vm_local = (create_flags & AMDGPU_GEM_CREATE_VM_ALWAYS_VALID) != 0,
         };
         model.allocated++;
      } else {
         RECORD(false);
      }
      break;
   }
   case DRM_IOCTL_AMDGPU_GEM_MMAP: {
      const union drm_amdgpu_gem_mmap *map = arg;
      /* The output replaces the input handle. Resolve it from the saved value. */
      if (mmap_handle && mmap_handle < MAX_BOS && model.bos[mmap_handle].size) {
         model.bos[mmap_handle].mmap_offset = map->out.addr_ptr;
         model.bos[mmap_handle].mappable = true;
      } else {
         RECORD(false);
      }
      break;
   }
   case DRM_IOCTL_GEM_CLOSE: {
      const uint32_t handle = ((const struct drm_gem_close *)arg)->handle;
      if (handle && handle < MAX_BOS && model.bos[handle].size) {
         RECORD(!model.bos[handle].mapping);
         model.bos[handle] = (struct bo){0};
         model.closed++;
         /* The kernel removes association-owned VA ranges on GEM close. */
         for (unsigned i = 0; i < MAX_VAS; i++)
            if (model.vas[i].handle == handle) {
               model.vas[i] = (struct mapping){0};
               model.unmapped++;
            }
      } else {
         RECORD(false);
      }
      break;
   }
   case DRM_IOCTL_SYNCOBJ_DESTROY: {
      struct sync *entry = sync_lookup(((const struct drm_syncobj_destroy *)arg)->handle);
      if (entry) {
         for (unsigned i = 0; model.pending && i < model.signal_count; i++)
            RECORD(model.signals[i].handle != entry->handle);
         *entry = (struct sync){0};
         model.destroyed++;
      } else {
         RECORD(false);
      }
      break;
   }
   case DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL: {
      const struct drm_syncobj_timeline_array *array = arg;
      const uint32_t *handles = (const void *)(uintptr_t)array->handles;
      const uint64_t *points = (const void *)(uintptr_t)array->points;
      for (unsigned i = 0; i < array->count_handles; i++) {
         struct sync *entry = sync_lookup(handles[i]);
         if (!entry || points[i] <= entry->point)
            return failure(EINVAL);
         entry->point = points[i];
      }
      break;
   }
   case DRM_IOCTL_SYNCOBJ_RESET: {
      const struct drm_syncobj_array *array = arg;
      const uint32_t *handles = (const void *)(uintptr_t)array->handles;
      for (unsigned i = 0; i < array->count_handles; i++) {
         struct sync *entry = sync_lookup(handles[i]);
         if (!entry)
            return failure(EINVAL);
         entry->binary = false;
         entry->point = 0;
      }
      break;
   }
   default:
      break;
   }
   return 0;
}

int phoenix2_model_ioctl(int fd, unsigned long request, void *arg, int (*forward)(int, unsigned long, ...))
{
   pthread_mutex_lock(&lock);
   int result = ioctl_under_lock(fd, request, arg, forward);
   int error = errno;
   pthread_mutex_unlock(&lock);
   errno = error;
   return result;
}

void *__real_mmap64(void *addr, size_t size, int prot, int flags, int fd, off64_t offset);
int __real_munmap(void *addr, size_t size);
void *__wrap_mmap64(void *addr, size_t size, int prot, int flags, int fd, off64_t offset);
int __wrap_munmap(void *addr, size_t size);

void *__wrap_mmap64(void *addr, size_t size, int prot, int flags, int fd, off64_t offset)
{
   void *mapped = __real_mmap64(addr, size, prot, flags, fd, offset);
   if (!model.active || mapped == MAP_FAILED || fd < 0 || offset < 0)
      return mapped;
   pthread_mutex_lock(&lock);
   for (unsigned i = 1; i < MAX_BOS; i++) {
      struct bo *bo = &model.bos[i];
      if (bo->mappable && bo->fd == fd && bo->mmap_offset == (uint64_t)offset) {
         RECORD(!bo->mapping && size <= bo->size);
         bo->mapping = mapped;
         bo->map_size = size;
         model.cpu_mapped++;
         break;
      }
   }
   pthread_mutex_unlock(&lock);
   return mapped;
}

int __wrap_munmap(void *addr, size_t size)
{
   int result = __real_munmap(addr, size);
   if (!model.active || result)
      return result;
   pthread_mutex_lock(&lock);
   for (unsigned i = 1; addr && i < MAX_BOS; i++) {
      struct bo *bo = &model.bos[i];
      if (bo->mapping == addr) {
         RECORD(bo->map_size == size);
         bo->mapping = NULL;
         bo->map_size = 0;
         model.cpu_unmapped++;
         break;
      }
   }
   pthread_mutex_unlock(&lock);
   return result;
}

bool phoenix2_model_retire(void)
{
   pthread_mutex_lock(&lock);
   if (model.pending) {
      model.canceled++;
      model.pending = false;
   }
   pthread_mutex_unlock(&lock);
   return !model.inconsistent;
}

bool phoenix2_model_finish(void)
{
   const bool canceled = model.fault == PHOENIX2_INCOMPLETE || model.fault == PHOENIX2_FENCE ||
                         model.fault == PHOENIX2_INTERRUPT;
   const bool complete = model.fault == PHOENIX2_NONE || model.fault == PHOENIX2_READBACK;
   const bool allocated_failed = model.fault == PHOENIX2_ALLOCATE;
   RECORD(model.submissions == !allocated_failed && model.completed == complete &&
          model.canceled == canceled);
   RECORD(model.fault == PHOENIX2_NONE || model.hit);
   RECORD(model.allocated && model.allocated == model.closed && model.mapped &&
          model.mapped == model.unmapped);
   RECORD(model.cpu_mapped && model.cpu_mapped == model.cpu_unmapped);
   RECORD(model.created && model.created == model.destroyed);
   RECORD(!model.pending);
   if (!model.inconsistent)
      printf("RESOURCES bo=%u/%u va=%u/%u cpu=%u/%u sync=%u/%u submissions=%u completed=%u canceled=%u\n",
             model.allocated, model.closed, model.mapped, model.unmapped, model.cpu_mapped,
             model.cpu_unmapped, model.created, model.destroyed, model.submissions, model.completed,
             model.canceled);
   return !model.inconsistent;
}
