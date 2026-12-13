/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef STELA_PHOENIX2_MODEL_H
#define STELA_PHOENIX2_MODEL_H

#include <stdbool.h>
#include <stdint.h>

enum phoenix2_fault {
   PHOENIX2_NONE,
   PHOENIX2_SUBMIT,
   PHOENIX2_INCOMPLETE,
   PHOENIX2_METADATA,
   PHOENIX2_RANGE,
   PHOENIX2_ALLOCATE,
   PHOENIX2_FENCE,
   PHOENIX2_SYNC,
   PHOENIX2_INTERRUPT,
   PHOENIX2_READBACK,
   PHOENIX2_MISSING,
   PHOENIX2_EARLY,
   PHOENIX2_REJECT_B,
   PHOENIX2_CANCEL_B,
   PHOENIX2_PREMATURE,
   PHOENIX2_BAD_SYNC,
   PHOENIX2_OVERLAP,
   PHOENIX2_DESTROY,
   PHOENIX2_FOREIGN_BUFFER,
   PHOENIX2_FOREIGN_SYNC,
   PHOENIX2_NO_BARRIER,
   PHOENIX2_STALE,
   PHOENIX2_PARTIAL,
   PHOENIX2_WRONG,

};

enum {
   PHOENIX2_LANES = 64,
   PHOENIX2_BYTES = PHOENIX2_LANES * 4,
   PHOENIX2_GUARD = 16,
   PHOENIX2_MAX_CODE = 1024,
   PHOENIX2_BATCHES = 2,
   PHOENIX2_POINT = 7
};

enum phoenix2_stage { PHOENIX2_SINGLE, PHOENIX2_PRODUCER, PHOENIX2_CONSUMER };

struct phoenix2_dispatch {
   uint64_t code_va, buffer_va, input_va;
   enum phoenix2_stage stage;
   unsigned batch;
   unsigned code_size, wave, push_sgpr;
   const void *code;
};

enum phoenix2_fault phoenix2_fault(void);
void phoenix2_model_arm(const struct phoenix2_dispatch *dispatch);
void phoenix2_model_allocation_phase(bool active);
bool phoenix2_model_retire(void);

bool phoenix2_model_batch(unsigned batch, uint64_t intermediate, uint64_t final);
bool phoenix2_model_read(unsigned batch, enum phoenix2_stage stage,
                         uint32_t words[PHOENIX2_LANES]);
void phoenix2_model_track_fence(void);
bool phoenix2_model_probe_destroy(void);

bool phoenix2_run_isa(uint8_t *code, unsigned size, unsigned wave, uint64_t input_va, uint64_t output_va,
                      const uint32_t input[PHOENIX2_LANES], uint32_t output[PHOENIX2_LANES]);

#endif
