/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A test-only interpreter for the NIR emitted by the qualification corpus.
 * Workgroups execute serially; lanes execute in instruction order through
 * active masks. Shared memory checks conflicts between workgroup barriers.
 */
#include "air_cpu.h"
#include "compiler/nir/nir_constant_expressions.h"

#include <stdio.h>

#define REQUIRE(x) do { if (!(x)) fail(e, #x); } while (0)

struct value {
   bool defined;
   nir_const_value data[NIR_MAX_VEC_COMPONENTS];
};

struct word_access {
   unsigned first_invocation;
   bool multiple_readers;
   bool written;
};

struct execution {
   nir_shader *shader;
   struct air_cpu_io *io;
   struct value *values;
   unsigned ssa_count;
   uint64_t all_lanes;
   unsigned first_invocation;
   unsigned workgroup_id[3];
   unsigned num_workgroups[3];
   const nir_instr *instruction;
   nir_block *prev[64];
   uint32_t shared[64];
   bool shared_written[64];
   struct word_access shared_accesses[64];
   struct word_access *ssbo_accesses;
};

static NORETURN void
fail(const struct execution *e, const char *reason)
{
   fprintf(stderr, "AIR CPU: %s\n", reason);
   if (e->instruction) {
      nir_print_instr(e->instruction, stderr);
      fputc('\n', stderr);
   }
   exit(1);
}

static struct value *
value_at(struct execution *e, const nir_def *def, unsigned lane)
{
   REQUIRE(lane < e->io->lanes && def->index < e->ssa_count);
   return &e->values[(size_t)def->index * e->io->lanes + lane];
}

static const nir_const_value *
read_value(struct execution *e, nir_src src, unsigned lane)
{
   const struct value *v = value_at(e, src.ssa, lane);
   REQUIRE(v->defined);
   return v->data;
}

static uint64_t
scalar(struct execution *e, nir_src src, unsigned lane)
{
   REQUIRE(src.ssa->num_components == 1);
   return nir_const_value_as_uint(*read_value(e, src, lane), src.ssa->bit_size);
}

static void
alu(struct execution *e, const nir_alu_instr *a, unsigned lane, nir_const_value *out)
{
   const nir_op_info *info = &nir_op_infos[a->op];
   nir_const_value args[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS];
   nir_const_value *sources[NIR_ALU_MAX_INPUTS];
   unsigned bits = nir_alu_type_get_type_size(info->output_type) ? 0 : a->def.bit_size;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      if (!bits && !nir_alu_type_get_type_size(info->input_types[i]))
         bits = a->src[i].src.ssa->bit_size;
      unsigned count = nir_ssa_alu_instr_src_components(a, i);
      const nir_const_value *src = read_value(e, a->src[i].src, lane);
      sources[i] = args[i];
      for (unsigned j = 0; j < count; j++)
         args[i][j] = src[a->src[i].swizzle[j]];
   }
   uint16_t poison = 0;
   nir_eval_const_opcode(a->op, out, &poison, a->def.num_components, bits ? bits : 32, sources,
                         e->shader->info.float_controls_execution_mode);
   REQUIRE(!poison);
}

static void
sample(struct execution *e, const nir_tex_instr *t, unsigned lane, nir_const_value *out)
{
   REQUIRE(e->io->texels && t->op == nir_texop_txl && t->sampler_dim == GLSL_SAMPLER_DIM_2D);
   REQUIRE(!t->is_array && !t->is_shadow && !t->is_sparse);
   REQUIRE(t->def.bit_size == 32 && t->def.num_components == 4 && t->dest_type == nir_type_float32);
   const nir_const_value *coord = NULL;
   bool lod_zero = false;
   unsigned bindings = 0;
   for (unsigned i = 0; i < t->num_srcs; i++) {
      nir_src src = t->src[i].src;
      switch (t->src[i].src_type) {
      case nir_tex_src_coord:
         REQUIRE(src.ssa->num_components == 2 && src.ssa->bit_size == 32);
         coord = read_value(e, src, lane);
         break;
      case nir_tex_src_lod:
         lod_zero = read_value(e, src, lane)[0].f32 == 0.0f;
         break;
      case nir_tex_src_texture_deref:
      case nir_tex_src_sampler_deref: {
         const nir_deref_instr *d = nir_src_as_deref(src);
         REQUIRE(d && d->deref_type == nir_deref_type_var);
         unsigned bit = t->src[i].src_type == nir_tex_src_texture_deref ? 1 : 2;
         REQUIRE(d->var->data.binding == bit);
         bindings |= bit;
         break;
      }
      default:
         fail(e, "unsupported texture operand");
      }
   }
   REQUIRE(coord && lod_zero && bindings == 3);
   REQUIRE(coord[0].f32 >= 0 && coord[0].f32 < 1 && coord[1].f32 >= 0 && coord[1].f32 < 1);
   unsigned x = (unsigned)(coord[0].f32 * 2), y = (unsigned)(coord[1].f32 * 2);
   for (unsigned i = 0; i < 4; i++)
      out[i].f32 = e->io->texels[2 * y + x][i];
}

static void
subgroup(struct execution *e, const nir_intrinsic_instr *i, unsigned lane,
         uint64_t active, nir_const_value *out)
{
   REQUIRE(active == e->all_lanes);
   unsigned width = e->io->subgroup;
   unsigned base = lane / width * width;
   uint64_t result = 0;
   switch (i->intrinsic) {
   case nir_intrinsic_shuffle: {
      uint64_t index = scalar(e, i->src[1], lane);
      REQUIRE(index < width);
      result = scalar(e, i->src[0], base + (unsigned)index);
      break;
   }
   case nir_intrinsic_ballot:
      REQUIRE(i->def.bit_size == 64);
      for (unsigned j = 0; j < width; j++)
         if (scalar(e, i->src[0], base + j))
            result |= UINT64_C(1) << j;
      break;
   case nir_intrinsic_reduce: {
      REQUIRE(nir_intrinsic_reduction_op(i) == nir_op_iadd &&
              !nir_intrinsic_cluster_size(i) && i->def.bit_size == 32);
      uint32_t sum = 0;
      for (unsigned j = 0; j < width; j++)
         sum += (uint32_t)scalar(e, i->src[0], base + j);
      result = sum;
      break;
   }
   default:
      fail(e, "unsupported subgroup operation");
   }
   REQUIRE(i->def.num_components == 1);
   *out = nir_const_value_for_uint(result, i->def.bit_size);
}

/* Read sharing is allowed. Once a word is written, the epoch's only
 * accessor must be that writer. The SSBO has no supported fence, so
 * its epoch spans the full dispatch. */
static bool
word_access(struct word_access *access, unsigned invocation, bool store)
{
   if (!access->first_invocation)
      access->first_invocation = invocation;
   bool other = access->first_invocation != invocation;
   if (store) {
      if (other || access->multiple_readers)
         return false;
      access->written = true;
   } else {
      if (other && access->written)
         return false;
      access->multiple_readers |= other;
   }
   return true;
}

static void
check_memory_access(struct execution *e, size_t word, unsigned lane, bool store, bool shared)
{
   struct word_access *accesses = shared ? e->shared_accesses : e->ssbo_accesses;
   if (!word_access(&accesses[word], e->first_invocation + lane, store)) {
      if (!shared)
         fail(e, "cross-invocation SSBO access conflicts with a write");
      if (store)
         fail(e, "conflicting shared write between workgroup barriers");
      fail(e, "cross-invocation shared read requires a workgroup shared-memory barrier");
   }
   if (shared && !store && !e->shared_written[word])
      fail(e, "read of uninitialized workgroup shared memory");
}

static void
memory(struct execution *e, const nir_intrinsic_instr *i, unsigned lane)
{
   bool store = i->intrinsic == nir_intrinsic_store_ssbo || i->intrinsic == nir_intrinsic_store_shared;
   bool shared = i->intrinsic == nir_intrinsic_load_shared || i->intrinsic == nir_intrinsic_store_shared;
   unsigned arg = store ? 1 : 0;
   if (!shared) {
      REQUIRE(scalar(e, i->src[arg], lane) == e->io->ssbo_slot);
      arg++;
   }
   uint64_t offset = scalar(e, i->src[arg], lane);
   if (shared) {
      REQUIRE(nir_intrinsic_base(i) == 0);
   }
   const nir_def *def = store ? i->src[0].ssa : &i->def;
   size_t count = shared ? e->shader->info.shared_size / 4 : e->io->ssbo_words;
   uint32_t *words = shared ? e->shared : e->io->ssbo;
   REQUIRE(def->bit_size == 32 && !(offset % 4));
   REQUIRE(offset / 4 <= count && def->num_components <= count - offset / 4);
   size_t word = offset / 4;
   if (store) {
      const nir_const_value *src = read_value(e, i->src[0], lane);
      unsigned mask = nir_intrinsic_write_mask(i);
      for (unsigned j = 0; j < def->num_components; j++) {
         if (!(mask & (1u << j)))
            continue;
         check_memory_access(e, word + j, lane, true, shared);
         if (shared)
            e->shared_written[word + j] = true;
         words[word + j] = src[j].u32;
      }
   } else {
      struct value *dst = value_at(e, def, lane);
      for (unsigned j = 0; j < def->num_components; j++) {
         check_memory_access(e, word + j, lane, false, shared);
         dst->data[j].u32 = words[word + j];
      }
      dst->defined = true;
   }
}

static void
invocation_position(struct execution *e, const nir_intrinsic_instr *i, unsigned lane,
                    nir_const_value *out)
{
   REQUIRE(e->shader->info.stage == MESA_SHADER_COMPUTE &&
           i->def.num_components == 3 && i->def.bit_size == 32);
   for (unsigned d = 0; d < 3; d++) {
      unsigned size = e->shader->info.workgroup_size[d];
      unsigned local = lane % size;
      lane /= size;
      switch (i->intrinsic) {
      case nir_intrinsic_load_local_invocation_id:
         out[d].u32 = local;
         break;
      case nir_intrinsic_load_global_invocation_id:
         out[d].u32 = e->workgroup_id[d] * size + local;
         break;
      case nir_intrinsic_load_workgroup_id:
         out[d].u32 = e->workgroup_id[d];
         break;
      case nir_intrinsic_load_num_workgroups:
         out[d].u32 = e->num_workgroups[d];
         break;
      default:
         fail(e, "unsupported invocation position");
      }
   }
}

static void
intrinsic(struct execution *e, const nir_intrinsic_instr *i, unsigned lane, uint64_t active)
{
   struct value *dst = nir_intrinsic_infos[i->intrinsic].has_dest ?
      value_at(e, &i->def, lane) : NULL;
   switch (i->intrinsic) {
   case nir_intrinsic_load_global_invocation_id:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_num_workgroups:
      invocation_position(e, i, lane, dst->data);
      break;
   case nir_intrinsic_load_local_invocation_index:
      REQUIRE(e->shader->info.stage == MESA_SHADER_COMPUTE &&
              i->def.num_components == 1 && i->def.bit_size == 32);
      dst->data[0].u32 = lane;
      break;
   case nir_intrinsic_load_subgroup_invocation:
      dst->data[0].u32 = lane % e->io->subgroup;
      break;
   case nir_intrinsic_load_subgroup_size:
      dst->data[0].u32 = e->io->subgroup;
      break;
   case nir_intrinsic_load_vertex_id:
      dst->data[0].u32 = e->io->vertex_id;
      break;
   case nir_intrinsic_get_ssbo_size:
      REQUIRE(scalar(e, i->src[0], lane) == e->io->ssbo_slot);
      dst->data[0].u32 = (uint32_t)(4 * e->io->ssbo_words);
      break;
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_load_shared:
   case nir_intrinsic_store_shared:
      memory(e, i, lane);
      return;
   case nir_intrinsic_shuffle:
   case nir_intrinsic_ballot:
   case nir_intrinsic_reduce:
      subgroup(e, i, lane, active, dst->data);
      break;
   case nir_intrinsic_store_deref: {
      const nir_deref_instr *d = nir_src_as_deref(i->src[0]);
      REQUIRE(lane == 0 && e->io->lanes == 1 && d && d->deref_type == nir_deref_type_var);
      REQUIRE(d->var->data.mode == nir_var_shader_out &&
              d->var->data.location == e->io->output_location);
      unsigned mask = nir_intrinsic_write_mask(i);
      REQUIRE(i->src[1].ssa->bit_size == 32 && i->src[1].ssa->num_components == 4);
      REQUIRE(!(mask & e->io->output_mask));
      const nir_const_value *src = read_value(e, i->src[1], lane);
      for (unsigned j = 0; j < 4; j++)
         if (mask & (1u << j))
            e->io->output[j] = src[j].u32;
      e->io->output_mask |= mask;
      return;
   }
   default:
      fail(e, "unsupported intrinsic");
   }
   dst->defined = true;
}

static void
instruction(struct execution *e, nir_instr *instr, uint64_t active)
{
   e->instruction = instr;
   if (instr->type == nir_instr_type_intrinsic &&
       nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_barrier) {
      const nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
      REQUIRE(e->shader->info.stage == MESA_SHADER_COMPUTE && active == e->all_lanes &&
              nir_intrinsic_execution_scope(i) == SCOPE_WORKGROUP);
      if (nir_intrinsic_memory_scope(i) == SCOPE_NONE) {
         REQUIRE(!nir_intrinsic_memory_semantics(i) && !nir_intrinsic_memory_modes(i));
      } else {
         REQUIRE(nir_intrinsic_memory_scope(i) == SCOPE_WORKGROUP &&
                 nir_intrinsic_memory_semantics(i) == NIR_MEMORY_ACQ_REL &&
                 nir_intrinsic_memory_modes(i) == nir_var_mem_shared);
         memset(e->shared_accesses, 0, sizeof(e->shared_accesses));
      }
      e->io->barriers++;
      return;
   }

   nir_def *def = nir_instr_def(instr);
   for (unsigned lane = 0; lane < e->io->lanes; lane++) {
      if (!(active & (UINT64_C(1) << lane)))
         continue;
      struct value *dst = def ? value_at(e, def, lane) : NULL;
      switch (instr->type) {
      case nir_instr_type_load_const:
         memcpy(dst->data, nir_instr_as_load_const(instr)->value,
                def->num_components * sizeof(dst->data[0]));
         break;
      case nir_instr_type_alu:
         alu(e, nir_instr_as_alu(instr), lane, dst->data);
         break;
      case nir_instr_type_phi: {
         nir_phi_src *incoming = nir_phi_get_src_from_block(nir_instr_as_phi(instr), e->prev[lane]);
         REQUIRE(incoming);
         memcpy(dst->data, read_value(e, incoming->src, lane),
                def->num_components * sizeof(dst->data[0]));
         break;
      }
      case nir_instr_type_tex:
         sample(e, nir_instr_as_tex(instr), lane, dst->data);
         break;
      case nir_instr_type_intrinsic:
         intrinsic(e, nir_instr_as_intrinsic(instr), lane, active);
         continue;
      case nir_instr_type_deref:
         REQUIRE(nir_instr_as_deref(instr)->deref_type == nir_deref_type_var);
         continue;
      case nir_instr_type_undef:
         /* A read fails through read_value; dead undefined components are harmless. */
         continue;
      default:
         fail(e, "unsupported instruction");
      }
      dst->defined = true;
   }
}

static void
body(struct execution *e, struct exec_list *list, uint64_t active)
{
   if (!active)
      return;

   foreach_list_typed(nir_cf_node, cf, node, list) {
      switch (cf->type) {
      case nir_cf_node_block: {
         nir_block *block = nir_cf_node_as_block(cf);
         nir_foreach_instr(instr, block)
            instruction(e, instr, active);
         for (unsigned lane = 0; lane < e->io->lanes; lane++)
            if (active & (UINT64_C(1) << lane))
               e->prev[lane] = block;
         break;
      }
      case nir_cf_node_if: {
         nir_if *branch = nir_cf_node_as_if(cf);
         uint64_t taken = 0;
         for (unsigned lane = 0; lane < e->io->lanes; lane++)
            if ((active & (UINT64_C(1) << lane)) && scalar(e, branch->condition, lane))
               taken |= UINT64_C(1) << lane;
         body(e, &branch->then_list, taken);
         body(e, &branch->else_list, active ^ taken);
         break;
      }
      default:
         fail(e, "unsupported control flow");
      }
   }
}

void
air_cpu_execute(nir_shader *shader, struct air_cpu_io *io)
{
   struct execution state = {.shader = shader, .io = io};
   struct execution *e = &state;
   REQUIRE(io->lanes > 0 && io->lanes <= 64 && io->subgroup > 0 &&
           io->lanes % io->subgroup == 0 && io->ssbo_words <= UINT32_MAX / 4 &&
           (!io->ssbo_words || io->ssbo));
   bool dispatch = io->workgroups[0] || io->workgroups[1] || io->workgroups[2];
   unsigned groups = 1;
   for (unsigned d = 0; d < 3; d++) {
      unsigned count = dispatch ? io->workgroups[d] : 1;
      REQUIRE(count && count <= 64 / groups);
      e->num_workgroups[d] = count;
      groups *= count;
   }
   if (shader->info.stage == MESA_SHADER_COMPUTE) {
      REQUIRE(!shader->info.workgroup_size_variable && shader->info.shared_size <= sizeof(e->shared));
      unsigned lanes = 1;
      for (unsigned d = 0; d < 3; d++) {
         unsigned size = shader->info.workgroup_size[d];
         REQUIRE(size && size <= io->lanes / lanes);
         lanes *= size;
      }
      REQUIRE(lanes == io->lanes);
   } else {
      REQUIRE((shader->info.stage == MESA_SHADER_VERTEX || shader->info.stage == MESA_SHADER_FRAGMENT) &&
              io->lanes == 1 && groups == 1);
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(shader);
   REQUIRE(impl && impl->structured);
   nir_validate_shader(shader, "AIR qualification CPU input");
   nir_index_ssa_defs(impl);
   e->ssa_count = impl->ssa_alloc;
   size_t values = (size_t)e->ssa_count * io->lanes;
   e->values = malloc(values * sizeof(*e->values));
   e->ssbo_accesses = calloc(io->ssbo_words, sizeof(*e->ssbo_accesses));
   REQUIRE(e->values && (!io->ssbo_words || e->ssbo_accesses));
   e->all_lanes = UINT64_MAX >> (64 - io->lanes);
   for (unsigned group = 0; group < groups; group++) {
      e->first_invocation = group * io->lanes + 1;
      unsigned index = group;
      for (unsigned d = 0; d < 3; d++) {
         e->workgroup_id[d] = index % e->num_workgroups[d];
         index /= e->num_workgroups[d];
      }
      memset(e->values, 0, values * sizeof(*e->values));
      memset(e->prev, 0, sizeof(e->prev));
      memset(e->shared_written, 0, sizeof(e->shared_written));
      memset(e->shared_accesses, 0, sizeof(e->shared_accesses));
      body(e, &impl->body, e->all_lanes);
   }
   free(e->ssbo_accesses);
   free(e->values);
}
