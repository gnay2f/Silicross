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
};

enum {
   PHOENIX2_LANES = 64,
   PHOENIX2_BYTES = PHOENIX2_LANES * 4,
   PHOENIX2_GUARD = 16,
   PHOENIX2_MAX_CODE = 1024
};

struct phoenix2_dispatch {
   uint64_t code_va, buffer_va;
   unsigned code_size, wave, push_sgpr;
   const void *code;
};

enum phoenix2_fault phoenix2_fault(void);
void phoenix2_model_arm(const struct phoenix2_dispatch *dispatch);
void phoenix2_model_allocation_phase(bool active);
bool phoenix2_model_retire(void);

bool phoenix2_run_isa(uint8_t *code, unsigned size, unsigned wave, uint64_t base,
                      uint32_t output[PHOENIX2_LANES]);

#endif
