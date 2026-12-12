/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef STELA_AIR_CPU_TEST_H
#define STELA_AIR_CPU_TEST_H

#include "compiler/nir/nir.h"

struct air_cpu_io {
   uint32_t *ssbo;
   size_t ssbo_words;
   unsigned ssbo_slot;
   unsigned lanes;
   unsigned subgroup;
   /* X, Y, Z workgroup counts. All zero defaults to one group. */
   unsigned workgroups[3];
   unsigned vertex_id;
   unsigned output_location;
   unsigned output_mask;
   uint32_t output[4];
   unsigned barriers;
   const float (*texels)[4]; /* Optional 2x2, level-zero, nearest texture. */
};

void air_cpu_execute(nir_shader *shader, struct air_cpu_io *io);
#endif
