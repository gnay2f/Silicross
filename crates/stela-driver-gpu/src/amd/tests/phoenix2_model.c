/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bounded model of the AMDGPU UAPI used by synthetic compute dispatches. */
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
#include <sys/ioctl.h>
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
    "missing", "early", "reject-b", "cancel-b", "premature", "bad-sync",
    "overlap", "destroy", "foreign-buffer", "foreign-sync", "no-barrier",
    "stale", "partial", "wrong",
};
struct batch {
   uint64_t intermediate_va, final_va;
   struct mapping intermediate, final;
   struct sync dependency;
   bool produced, consumed, intermediate_visible, final_visible;
};

static struct {
   bool dependent;
   struct batch batches[PHOENIX2_BATCHES];
   enum phoenix2_stage pending_stage;
   unsigned pending_batch;
   bool pending_visible, tracking_fence;
   uint32_t expected_fence, pending_fence;
   struct mapping input;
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
   uint32_t output_words[PHOENIX2_LANES], before[PHOENIX2_LANES];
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

void phoenix2_model_start(const char *name, bool dependent)
{
   for (unsigned i = 0; i < ARRAY_SIZE(faults); i++) {
      if (i && (i >= PHOENIX2_MISSING) != dependent)
         continue;
      if (!strcmp(name, faults[i]) && stela_phoenix2_bo_io) {
         model.active = true;
         model.dependent = dependent;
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

static bool overlaps(uint64_t left, uint64_t right)
{
   return left <= right ? right - left < PHOENIX2_BYTES : left - right < PHOENIX2_BYTES;
}

bool phoenix2_model_batch(unsigned index, uint64_t intermediate, uint64_t final)
{
   if (!model.dependent || index >= PHOENIX2_BATCHES || !intermediate || !final ||
       overlaps(intermediate, final) || model.batches[index].intermediate_va)
      return false;
   for (unsigned i = 0; i < PHOENIX2_BATCHES; i++) {
      const struct batch *batch = &model.batches[i];
      if (batch->intermediate_va &&
          (overlaps(intermediate, batch->intermediate_va) || overlaps(intermediate, batch->final_va) ||
           overlaps(final, batch->intermediate_va) || overlaps(final, batch->final_va)))
         return false;
   }
   model.batches[index].intermediate_va = intermediate;
   model.batches[index].final_va = final;
   return true;
}

bool phoenix2_model_read(unsigned index, enum phoenix2_stage stage, uint32_t words[PHOENIX2_LANES])
{
   if (index >= PHOENIX2_BATCHES)
      return false;
   pthread_mutex_lock(&lock);
   const struct batch *batch = &model.batches[index];
   const bool producer = stage == PHOENIX2_PRODUCER;
   const struct mapping at = producer ? batch->intermediate : batch->final;
   const struct bo *bo = &model.bos[at.handle];
   const bool allowed = at.handle && bo->mapping && range(at.offset, PHOENIX2_BYTES, 0, bo->map_size) &&
                        (producer ? batch->intermediate_visible : batch->final_visible);
   if (allowed)
      memcpy(words, (const uint8_t *)bo->mapping + at.offset, PHOENIX2_BYTES);
   else if (!producer && model.fault == PHOENIX2_PREMATURE && model.pending &&
            model.pending_stage == PHOENIX2_CONSUMER && model.pending_batch == index)
      model.hit = true;
   pthread_mutex_unlock(&lock);
   return allowed;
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

void phoenix2_model_track_fence(void)
{
   pthread_mutex_lock(&lock);
   model.tracking_fence = true;
   model.expected_fence = 0;
   pthread_mutex_unlock(&lock);
}

static bool pending_unsignaled(void)
{
   const struct sync *fence = sync_lookup(model.pending_fence);
   if (!fence || fence->binary)
      return false;
   if (model.pending_stage == PHOENIX2_PRODUCER) {
      const struct sync dependency = model.batches[model.pending_batch].dependency;
      const struct sync *timeline = sync_lookup(dependency.handle);
      return timeline && timeline->point < dependency.point;
   }
   return true;
}

static bool complete(void)
{
   if (!model.pending)
      return false;
   if (model.fault == PHOENIX2_READBACK)
      model.output_words[0] ^= 1;
   const bool producer = model.pending_stage == PHOENIX2_PRODUCER;
   const bool consumer = model.pending_stage == PHOENIX2_CONSUMER;
   size_t bytes = sizeof(model.output_words);
   /* These mutations corrupt A's committed backing, never B's computed result. */
   if (producer && model.fault == PHOENIX2_WRONG)
      model.output_words[0] ^= 1;
   if (producer && model.fault == PHOENIX2_PARTIAL)
      bytes -= sizeof(model.output_words[0]);
   if (!(producer && model.fault == PHOENIX2_STALE) &&
       !stela_phoenix2_bo_io(model.fd, model.output.handle, model.output.offset, model.output_words, bytes, true))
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
   if (producer || consumer) {
      struct batch *batch = &model.batches[model.pending_batch];
      if (producer) {
         batch->intermediate = model.output;
         batch->produced = true;
         batch->intermediate_visible = model.pending_visible;
      } else {
         batch->final = model.output;
         batch->consumed = true;
         batch->final_visible = model.pending_visible;
         model.hit |= model.fault == PHOENIX2_STALE || model.fault == PHOENIX2_PARTIAL ||
                      model.fault == PHOENIX2_WRONG;
      }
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
   if (model.tracking_fence) {
      model.tracking_fence = false;
      const struct sync *entry = count == 1 && (!points || !points[0]) ? sync_lookup(handles[0]) : NULL;
      if (!entry || entry->binary)
         return failure(EINVAL);
      model.expected_fence = entry->handle;
   }
   bool job = false;
   for (unsigned i = 0; i < count; i++) {
      if (!sync_lookup(handles[i]))
         return failure(EINVAL);
      if (model.dependent) {
         job |= model.pending && handles[i] == model.pending_fence && (!points || !points[i]);
      } else {
         for (unsigned j = 0; model.pending && j < model.signal_count; j++)
            job |= handles[i] == model.signals[j].handle && (points ? points[i] : 0) == model.signals[j].point;
      }
   }
   if (job) {
      if (model.fault == PHOENIX2_CANCEL_B && model.pending_stage == PHOENIX2_CONSUMER) {
         model.hit = true;
         return failure(ETIME);
      }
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
   bool dispatched, visibility_packet;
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
             registers[y] != 1 || registers[z] != 1 || d->push_sgpr > ARRAY_SIZE(state->registers) - 4 ||
             !written[d->push_sgpr] || !written[d->push_sgpr + 1]) {
            fprintf(stderr, "Phoenix2 dispatch metadata did not match its pipeline\n");

            return -EINVAL;
         }
         const uint64_t argument = registers[d->push_sgpr] | (uint64_t)registers[d->push_sgpr + 1] << 32;
         if (d->stage == PHOENIX2_CONSUMER) {
            if (argument != d->input_va || !written[d->push_sgpr + 2] || !written[d->push_sgpr + 3])
               return -ERANGE;
            const uint64_t destination = registers[d->push_sgpr + 2] |
                                         (uint64_t)registers[d->push_sgpr + 3] << 32;
            if (destination != d->buffer_va)
               return -ERANGE;
         } else if (argument != d->buffer_va) {
            return -ERANGE;
         }
         state->dispatched = true;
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
      } else if (op == PKT3_ACQUIRE_MEM) {
         /* Standard GFX11 GCR form emitted by this pinned RADV for
          * COMPUTE_SHADER/SHADER_WRITE -> HOST/HOST_READ. Check only the
          * packet and its GL2 writeback request, never CPU cache behavior. */
         state->visibility_packet |= state->dispatched && words == 7 && G_587_GL2_WB(ib[i + 6]);
      } else {
         /* These packets are setup, cache or bookkeeping for the bounded
          * compute case. Their device-side effects are outside this model. */
         switch (op) {
         case PKT3_NOP:
         case PKT3_CONTEXT_CONTROL:
         case PKT3_WRITE_DATA:
         case PKT3_EVENT_WRITE:
         case PKT3_RELEASE_MEM:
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
   const bool producer = d->stage == PHOENIX2_PRODUCER;
   const bool consumer = d->stage == PHOENIX2_CONSUMER;
   if (d->batch >= PHOENIX2_BATCHES || model.dependent != (producer || consumer))
      return failure(EINVAL);
   struct batch *batch = &model.batches[d->batch];
   if (consumer && (!batch->produced || model.pending)) {
      model.hit = model.fault == PHOENIX2_EARLY && !batch->produced && model.pending && pending_unsignaled();
      return failure(EINVAL);
   }
   if (consumer && model.fault == PHOENIX2_REJECT_B) {
      model.hit = true;
      return failure(ECANCELED);
   }
   const uint64_t *chunks = (const void *)(uintptr_t)request->in.chunks;
   if (!chunks || !request->in.num_chunks || request->in.num_chunks > 32 || model.pending)
      return failure(EINVAL);
   struct residency bo_list = {0};
   const struct drm_amdgpu_cs_chunk_ib *ibs[8];
   unsigned ib_count = 0, signals = 0;
   bool dependency = false;
   uint32_t signal_dependency = 0;
   bool signals_fence = false;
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
            const bool inject = consumer && point == PHOENIX2_POINT && model.fault == PHOENIX2_BAD_SYNC;
            const uint32_t handle = inject ? UINT32_MAX : waits[j].handle;
            if (!is_signaled(sync_lookup(handle), point)) {
               model.hit = inject || (model.fault == PHOENIX2_SYNC && waits[j].point == 5);
               return failure(EINVAL);
            }
            dependency |= consumer ? point == batch->dependency.point && handle == batch->dependency.handle
                                   : point == 5;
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
            if (producer && signal.point == PHOENIX2_POINT) {
               if (signal_dependency)
                  return failure(EINVAL);
               signal_dependency = signal.handle;
            }
            signals_fence |= signal.handle == model.expected_fence && !signal.point;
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
   if (consumer && !dependency) {
      model.hit = model.fault == PHOENIX2_MISSING || model.fault == PHOENIX2_FOREIGN_SYNC;
      return failure(EINVAL);
   }
   if (!ib_count || !bo_list.list || !signals || (producer ? !signal_dependency : !dependency) ||
       (model.dependent && !signals_fence)) {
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
   struct mapping input = output;
   if (consumer) {
      input = resolve(&bo_list, d->input_va, PHOENIX2_BYTES, AMDGPU_VM_PAGE_READABLE);
      if (!input.handle)
         return failure(EINVAL);
      if (input.handle == output.handle && overlaps(input.offset, output.offset)) {
         model.hit = model.fault == PHOENIX2_OVERLAP;
         return failure(EINVAL);
      }
      if (d->input_va != batch->intermediate_va || input.handle != batch->intermediate.handle ||
          input.offset != batch->intermediate.offset || d->buffer_va != batch->final_va || batch->consumed) {
         model.hit = model.fault == PHOENIX2_FOREIGN_BUFFER;
         return failure(EINVAL);
      }
   } else if (producer && (d->buffer_va != batch->intermediate_va || batch->produced)) {
      return failure(EINVAL);
   }
   uint32_t input_words[PHOENIX2_LANES];
   if (!stela_phoenix2_bo_io(fd, input.handle, input.offset, input_words, sizeof(input_words), false) ||
       !phoenix2_run_isa(code, d->code_size, d->wave, consumer ? d->input_va : d->buffer_va,
                        d->buffer_va, input_words, model.output_words)) {
      fprintf(stderr, "Phoenix2 CPU interpretation refused the submitted shader\n");
      return failure(EINVAL);
   }

   if (model.dependent &&
       !stela_phoenix2_bo_io(fd, output.handle, output.offset, model.before, sizeof(model.before), false))
      return failure(EINVAL);
   if (producer)
      batch->dependency = (struct sync){.handle = signal_dependency, .point = PHOENIX2_POINT};
   if ((producer || consumer) && !state.visibility_packet) {
      if (!(consumer && model.fault == PHOENIX2_NO_BARRIER))
         return failure(EINVAL);
      model.hit = true;
   }
   model.pending = true;
   model.pending_stage = d->stage;
   model.pending_fence = model.expected_fence;
   model.pending_batch = d->batch;
   model.pending_visible = state.visibility_packet;
   model.input = input;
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
   if (model.dependent && model.pending) {
      if (request == DRM_IOCTL_GEM_CLOSE) {
         const uint32_t handle = ((const struct drm_gem_close *)arg)->handle;
         if (handle == model.output.handle || handle == model.input.handle)
            return failure(EBUSY);
      }
      if (request == DRM_IOCTL_SYNCOBJ_DESTROY) {
         const uint32_t handle = ((const struct drm_syncobj_destroy *)arg)->handle;
         for (unsigned i = 0; i < model.signal_count; i++)
            if (model.signals[i].handle == handle)
               return failure(EBUSY);
         if (model.pending_stage == PHOENIX2_CONSUMER &&
             handle == model.batches[model.pending_batch].dependency.handle)
            return failure(EBUSY);
      }
   }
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

bool phoenix2_model_probe_destroy(void)
{
   if (!model.pending || model.fault != PHOENIX2_DESTROY || !model.signal_count)
      return false;
   struct drm_gem_close bo = {.handle = model.output.handle};
   struct drm_syncobj_destroy syncobj = {.handle = model.pending_fence};
   /* Test the ioctl boundary, without invalidating live Vulkan objects. */
   if (ioctl(model.fd, DRM_IOCTL_GEM_CLOSE, &bo) != -1 || errno != EBUSY ||
       ioctl(model.fd, DRM_IOCTL_SYNCOBJ_DESTROY, &syncobj) != -1 || errno != EBUSY)
      return false;
   model.hit = true;
   return true;
}

bool phoenix2_model_retire(void)
{
   pthread_mutex_lock(&lock);
   if (model.pending) {
      if (model.dependent) {
         uint32_t actual[PHOENIX2_LANES];
         RECORD(stela_phoenix2_bo_io(model.fd, model.output.handle, model.output.offset, actual, sizeof(actual), false) &&
                !memcmp(model.before, actual, sizeof(actual)));
         /* For the early-consumer case, check this before rejecting the
          * submission: RADV can wake userspace synchronization after device
          * loss. Those wakeups cannot commit or expose model output. */
         if (model.fault != PHOENIX2_EARLY)
            RECORD(pending_unsignaled());
      }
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
   if (!model.dependent)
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
